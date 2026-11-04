#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/PerfLines.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/ConsensusTransSetSF.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/TransactionMaster.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/SeqRelayTracker.h>
#include <xrpld/overlay/TxBatchStore.h>
#include <xrpld/overlay/TxBatches.h>
#include <xrpld/overlay/detail/Handshake.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/SHAMapHash.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/protocol/tokens.h>
#include <xrpl/resource/Charge.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/server/NetworkOPs.h>

#include <xrpl.pb.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

using namespace jtx;

class TxBatch_test : public beast::unit_test::Suite
{
    using Clock = TxBatchStore::Clock;

    struct KeyPair
    {
        PublicKey pk;
        SecretKey sk;
    };

    static KeyPair
    makeKeys()
    {
        auto [pk, sk] = randomKeyPair(KeyType::Secp256k1);
        return {.pk = pk, .sk = sk};
    }

    // A batch of `txs` signed by `author`, as TxBatchStore holds it.
    static std::shared_ptr<TxBatch const>
    makeStoreBatch(
        KeyPair const& author,
        std::uint64_t seq,
        LedgerIndex ledgerSeq,
        std::vector<std::shared_ptr<STTx const>> txs)
    {
        auto batch = std::make_shared<TxBatch>(author.pk);
        std::vector<uint256> ids;
        ids.reserve(txs.size());
        for (auto const& tx : txs)
            ids.push_back(tx->getTransactionID());
        batch->digest = txBatchDigest(author.pk, seq, ledgerSeq, ids);
        batch->seq = seq;
        batch->ledgerSeq = ledgerSeq;
        batch->txs = std::move(txs);
        batch->signature = signDigest(author.pk, author.sk, batch->digest);
        return batch;
    }

    // A signed TMTxBatch carrying `raws` as its transactions.
    static std::shared_ptr<protocol::TMTxBatch>
    makeWireBatch(
        KeyPair const& author,
        std::uint64_t seq,
        LedgerIndex ledgerSeq,
        std::vector<std::string> const& raws,
        std::optional<KeyPair> signer = std::nullopt)
    {
        std::vector<uint256> ids;
        ids.reserve(raws.size());
        for (auto const& raw : raws)
            ids.push_back(sha512Half(HashPrefix::TransactionId, makeSlice(raw)));
        auto const digest = txBatchDigest(author.pk, seq, ledgerSeq, ids);
        auto const& by = signer ? *signer : author;
        auto const sig = signDigest(by.pk, by.sk, digest);
        auto m = std::make_shared<protocol::TMTxBatch>();
        m->set_authorkey(author.pk.data(), author.pk.size());
        m->set_sequence(seq);
        m->set_ledgerseq(ledgerSeq);
        for (auto const& raw : raws)
            m->add_transactions(raw);
        m->set_signature(sig.data(), sig.size());
        return m;
    }

    static std::string
    serialized(STTx const& tx)
    {
        Serializer s;
        tx.add(s);
        return {reinterpret_cast<char const*>(s.data()), s.size()};
    }

    static std::shared_ptr<protocol::TMBatchAck>
    makeAck(KeyPair const& validator, uint256 const& digest, LedgerIndex ledgerSeq)
    {
        auto const sig =
            signDigest(validator.pk, validator.sk, txBatchAckDigest(digest, ledgerSeq));
        auto m = std::make_shared<protocol::TMBatchAck>();
        m->set_digest(digest.data(), digest.size());
        m->set_validatorkey(validator.pk.data(), validator.pk.size());
        m->set_signature(sig.data(), sig.size());
        m->set_ledgerseq(ledgerSeq);
        return m;
    }

    // An Env with [tx_batch] enabled that trusts `trusted`; a validator when `asValidator`.
    static std::unique_ptr<Config>
    batchConfig(
        bool asValidator,
        std::vector<PublicKey> const& trusted,
        std::size_t sealTxs = kTxBatchMaxTxs,
        std::size_t certifyAcks = 2)
    {
        auto cfg = envconfig();
        if (asValidator)
            cfg = validator(std::move(cfg), "");
        cfg->txBatchEnable = true;
        cfg->txBatchSealTxs = sealTxs;
        cfg->txBatchCertifyAcks = certifyAcks;
        for (auto const& pk : trusted)
            cfg->section(Sections::kValidators).append(toBase58(TokenType::NodePublic, pk));
        return cfg;
    }

    // A peer that negotiated transaction batches.
    static std::shared_ptr<CapturePeer>
    makeBatchPeer(Env& env)
    {
        HttpRequestType request;
        request.insert(
            "X-Protocol-Ctl", makeFeaturesRequestHeader(false, false, false, false, true));
        return makeCapturePeer(env, std::nullopt, std::move(request));
    }

    // Every message of `type` sent to `peer`, parsed as M.
    template <class M>
    static std::vector<M>
    sentOf(CapturePeer const& peer, protocol::MessageType type)
    {
        // Message header: 4 bytes of size and flags, then 2 bytes of message type.
        constexpr std::size_t kHeaderBytes = 6;
        std::vector<M> out;
        for (auto const& m : peer.sent())
        {
            auto const& buffer = m->getBuffer(compression::Compressed::Off);
            if (buffer.size() < kHeaderBytes)
                continue;
            if (((buffer[4] << 8) | buffer[5]) != type)
                continue;
            M msg;
            if (msg.ParseFromArray(
                    buffer.data() + kHeaderBytes, static_cast<int>(buffer.size() - kHeaderBytes)))
                out.push_back(std::move(msg));
        }
        return out;
    }

    static uint256
    digestOf(protocol::TMTxBatch const& m)
    {
        std::vector<uint256> ids;
        for (auto const& raw : m.transactions())
            ids.push_back(sha512Half(HashPrefix::TransactionId, makeSlice(raw)));
        return txBatchDigest(PublicKey{makeSlice(m.authorkey())}, m.sequence(), m.ledgerseq(), ids);
    }

    static bool
    charged(CapturePeer const& peer, resource::Charge const& fee)
    {
        auto const charges = peer.charges();
        return peer.feeCharge() == fee ||
            std::ranges::any_of(charges, [&fee](auto const& c) { return c == fee; });
    }

    // Two funded accounts and `n` signed payments between them.
    static std::vector<std::shared_ptr<STTx const>>
    payments(Env& env, std::size_t n)
    {
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();
        std::vector<std::shared_ptr<STTx const>> out;
        out.reserve(n);
        auto const first = env.seq(alice);
        for (std::size_t i = 0; i < n; ++i)
            out.push_back(env.jt(pay(alice, bob, XRP(1)), Seq(first + i)).stx);
        // A validator queued the funding transactions it applied; seal them before any peer.
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        return out;
    }

    // `n` unsigned payments with sequences from `first`; the store reads only their IDs.
    static std::vector<std::shared_ptr<STTx const>>
    unsignedPayments(std::uint32_t first, std::size_t n)
    {
        std::vector<std::shared_ptr<STTx const>> out;
        out.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i)
        {
            out.push_back(std::make_shared<STTx const>(ttPAYMENT, [seq = first + i](STObject& tx) {
                tx.setFieldU32(sfSequence, seq);
            }));
        }
        return out;
    }

    // The IDs of the transactions of `batches`, in batch order.
    static std::vector<uint256>
    batchTxIds(std::span<std::shared_ptr<TxBatch const> const> batches)
    {
        std::vector<uint256> ids;
        for (auto const& b : batches)
        {
            for (auto const& tx : b->txs)
                ids.push_back(tx->getTransactionID());
        }
        return ids;
    }

    // Every transaction forEachPositionTx yields for `closingSeq`, in yield order.
    static std::vector<uint256>
    positionIds(TxBatchStore const& store, LedgerIndex closingSeq)
    {
        std::vector<uint256> ids;
        store.forEachPositionTx(
            closingSeq, [&ids](auto const& tx) { ids.push_back(tx->getTransactionID()); });
        return ids;
    }

    //--------------------------------------------------------------------------
    // TxBatchStore

    void
    testDigest()
    {
        testcase("Digest covers author, sequence, ledger and transaction IDs");
        auto const a = makeKeys();
        auto const b = makeKeys();
        std::vector<uint256> const ids{uint256{1}, uint256{2}};
        std::vector<uint256> const swapped{uint256{2}, uint256{1}};
        auto const d = txBatchDigest(a.pk, 7, 10, ids);
        BEAST_EXPECT(d == txBatchDigest(a.pk, 7, 10, ids));
        BEAST_EXPECT(d != txBatchDigest(b.pk, 7, 10, ids));
        BEAST_EXPECT(d != txBatchDigest(a.pk, 8, 10, ids));
        BEAST_EXPECT(d != txBatchDigest(a.pk, 7, 11, ids));
        BEAST_EXPECT(d != txBatchDigest(a.pk, 7, 10, swapped));
        BEAST_EXPECT(txBatchAckDigest(d, 10) != d);
        BEAST_EXPECT(txBatchAckDigest(d, 10) != txBatchAckDigest(d, 11));
    }

    void
    testCertification()
    {
        testcase("A batch is certified by distinct validator acknowledgements");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const v3 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2};
        auto const batch = makeStoreBatch(author, 1, 5, {});
        BEAST_EXPECT(store.claim(author.pk, 1, batch->digest) == TxBatchStore::Claim::New);
        BEAST_EXPECT(store.add(batch, now) == TxBatchStore::Added::New);
        BEAST_EXPECT(store.held(batch->digest));
        // The author's own acknowledgement counts once.
        BEAST_EXPECT(!store.addAck(batch->digest, author.pk, std::nullopt, now, batch->ledgerSeq));
        BEAST_EXPECT(!store.addAck(batch->digest, author.pk, 4, now, batch->ledgerSeq));
        BEAST_EXPECT(!store.certified(batch->digest));
        BEAST_EXPECT(store.addAck(batch->digest, v2.pk, 4, now, batch->ledgerSeq));
        BEAST_EXPECT(store.certified(batch->digest));
        // Further acknowledgements do not certify it again.
        BEAST_EXPECT(!store.addAck(batch->digest, v3.pk, 5, now, batch->ledgerSeq));
        BEAST_EXPECT(store.add(batch, now) == TxBatchStore::Added::Duplicate);

        TxBatchStore three{3};
        three.add(batch, now);
        BEAST_EXPECT(!three.addAck(batch->digest, author.pk, std::nullopt, now, batch->ledgerSeq));
        BEAST_EXPECT(!three.addAck(batch->digest, v2.pk, 1, now, batch->ledgerSeq));
        BEAST_EXPECT(three.addAck(batch->digest, v3.pk, 2, now, batch->ledgerSeq));
    }

    void
    testClaim()
    {
        testcase("A second digest for an author's sequence is an equivocation");
        auto const author = makeKeys();
        TxBatchStore store{2};
        BEAST_EXPECT(store.claim(author.pk, 9, uint256{1}) == TxBatchStore::Claim::New);
        BEAST_EXPECT(store.claim(author.pk, 9, uint256{1}) == TxBatchStore::Claim::Same);
        BEAST_EXPECT(store.claim(author.pk, 9, uint256{2}) == TxBatchStore::Claim::Equivocation);
        BEAST_EXPECT(store.claim(author.pk, 10, uint256{2}) == TxBatchStore::Claim::New);
    }

    void
    testFetchList()
    {
        testcase("A certified batch this node lacks is asked for from its acknowledgers");
        using namespace std::chrono_literals;
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2};
        auto const batch = makeStoreBatch(author, 1, 5, {});
        BEAST_EXPECT(!store.addAck(batch->digest, author.pk, 11, now, batch->ledgerSeq));
        BEAST_EXPECT(store.toFetch(now, 250ms).empty());
        BEAST_EXPECT(store.addAck(batch->digest, v2.pk, 12, now, batch->ledgerSeq));
        BEAST_EXPECT(store.certified(batch->digest));
        BEAST_EXPECT(!store.held(batch->digest));
        auto const ask = store.toFetch(now, 250ms);
        if (BEAST_EXPECT(ask.size() == 1))
        {
            BEAST_EXPECT(ask.front().first == batch->digest);
            BEAST_EXPECT((ask.front().second == std::vector<TxBatchStore::PeerId>{11, 12}));
        }
        // Not asked again until the retry interval passes.
        BEAST_EXPECT(store.toFetch(now + 100ms, 250ms).empty());
        BEAST_EXPECT(store.toFetch(now + 300ms, 250ms).size() == 1);
        BEAST_EXPECT(store.add(batch, now) == TxBatchStore::Added::New);
        BEAST_EXPECT(store.toFetch(now + 1s, 250ms).empty());
        BEAST_EXPECT(store.held(batch->digest) && store.certified(batch->digest));
    }

    void
    testUncertifiedResend()
    {
        testcase("An author's batch that stays uncertified is due to be sent again");
        using namespace std::chrono_literals;
        auto const author = makeKeys();
        auto const other = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2};
        auto const mine = makeStoreBatch(author, 1, 5, {});
        auto const theirs = makeStoreBatch(other, 1, 5, {});
        for (auto const& b : {mine, theirs})
        {
            store.add(b, now);
            store.addAck(b->digest, PublicKey{b->author}, std::nullopt, now, b->ledgerSeq);
        }
        BEAST_EXPECT(store.uncertified(author.pk, now + 100ms, 250ms).empty());
        auto due = store.uncertified(author.pk, now + 300ms, 250ms);
        if (BEAST_EXPECT(due.size() == 1))
            BEAST_EXPECT(due.front()->digest == mine->digest);
        // Not again until another retry interval passes.
        BEAST_EXPECT(store.uncertified(author.pk, now + 400ms, 250ms).empty());
        BEAST_EXPECT(store.uncertified(author.pk, now + 600ms, 250ms).size() == 1);
        store.addAck(mine->digest, v2.pk, 3, now, mine->ledgerSeq);
        BEAST_EXPECT(store.uncertified(author.pk, now + 2s, 250ms).empty());
    }

    void
    testPositionTxs()
    {
        testcase("Positions take certified batches sealed before the closing ledger");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        Env env{*this, envconfig()};
        auto const txs = payments(env, 4);
        TxBatchStore store{2};
        auto const early = makeStoreBatch(author, 1, 5, {txs[0], txs[1]});
        auto const late = makeStoreBatch(author, 2, 6, {txs[2]});
        auto const uncertified = makeStoreBatch(author, 3, 5, {txs[3]});
        // A second batch repeating a transaction yields it once.
        auto const repeat = makeStoreBatch(v2, 1, 4, {txs[1]});
        for (auto const& b : {early, late, uncertified, repeat})
        {
            store.add(b, now);
            store.addAck(b->digest, author.pk, std::nullopt, now, b->ledgerSeq);
        }
        for (auto const& b : {early, late, repeat})
            store.addAck(b->digest, v2.pk, 1, now, b->ledgerSeq);

        auto collect = [&](LedgerIndex closing) {
            std::vector<uint256> ids;
            store.forEachPositionTx(
                closing, [&ids](auto const& tx) { ids.push_back(tx->getTransactionID()); });
            std::ranges::sort(ids);
            return ids;
        };
        auto idsOf = [](std::vector<std::shared_ptr<STTx const>> const& v) {
            std::vector<uint256> ids;
            ids.reserve(v.size());
            for (auto const& tx : v)
                ids.push_back(tx->getTransactionID());
            std::ranges::sort(ids);
            return ids;
        };
        BEAST_EXPECT(collect(6) == idsOf({txs[0], txs[1]}));
        BEAST_EXPECT(collect(7) == idsOf({txs[0], txs[1], txs[2]}));
        BEAST_EXPECT(store.pending(txs[0]->getTransactionID()));

        // A built ledger resolves what it applied; retries stay.
        std::vector<uint256> const applied{txs[0]->getTransactionID()};
        store.resolve(6, applied, now);
        BEAST_EXPECT(!store.pending(txs[0]->getTransactionID()));
        BEAST_EXPECT(collect(7) == idsOf({txs[1], txs[2]}));

        // Batches sealed more than kTxBatchHoldLedgers before the built ledger are dropped.
        store.resolve(5 + kTxBatchHoldLedgers + 1, {}, now);
        BEAST_EXPECT(!store.held(early->digest));
        BEAST_EXPECT(store.held(late->digest));
        BEAST_EXPECT(collect(5 + kTxBatchHoldLedgers + 2) == idsOf({txs[2]}));

        // A batch sealed before the dropped ones is stale on arrival.
        auto const stale = makeStoreBatch(v2, 2, 3, {txs[3]});
        BEAST_EXPECT(store.add(stale, now) == TxBatchStore::Added::Stale);
        BEAST_EXPECT(!store.held(stale->digest));
    }

    void
    testPositionTxLookup()
    {
        testcase("A transaction is a position transaction by the batches that carry it");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        Env env{*this, envconfig()};
        auto const txs = payments(env, 6);
        auto const id = [&txs](std::size_t i) { return txs[i]->getTransactionID(); };
        TxBatchStore store{2};
        auto const early = makeStoreBatch(author, 1, 5, {txs[0], txs[1]});
        auto const late = makeStoreBatch(author, 2, 6, {txs[2]});
        auto const uncertified = makeStoreBatch(author, 3, 5, {txs[3]});
        auto failedPreflight = std::make_shared<TxBatch>(*makeStoreBatch(author, 4, 5, {txs[4]}));
        failedPreflight->excluded.insert(id(4));
        std::shared_ptr<TxBatch const> const excluding = std::move(failedPreflight);
        for (auto const& b : {early, late, uncertified, excluding})
        {
            store.add(b, now);
            store.addAck(b->digest, author.pk, std::nullopt, now, b->ledgerSeq);
        }
        for (auto const& b : {early, late})
            store.addAck(b->digest, v2.pk, 1, now, b->ledgerSeq);
        store.addAck(excluding->digest, v2.pk, 1, now, excluding->ledgerSeq);
        // Certified but not held.
        auto const unheld = makeStoreBatch(v2, 1, 5, {txs[5]});
        store.addAck(unheld->digest, author.pk, 1, now, 5);
        store.addAck(unheld->digest, v2.pk, 1, now, unheld->ledgerSeq);

        // Held, certified, sealed before the closing ledger opened and unresolved.
        BEAST_EXPECT(store.positionTx(id(0), 6));
        BEAST_EXPECT(store.positionTx(id(1), 6));
        // Sealed while the closing ledger was open.
        BEAST_EXPECT(!store.positionTx(id(2), 6));
        BEAST_EXPECT(store.positionTx(id(2), 7));
        BEAST_EXPECT(!store.positionTx(id(0), 5));
        // Not certified, failed this node's preflight, or not held.
        BEAST_EXPECT(!store.positionTx(id(3), 6));
        BEAST_EXPECT(!store.positionTx(id(4), 6));
        BEAST_EXPECT(!store.positionTx(id(5), 6));
        // In no batch.
        BEAST_EXPECT(!store.positionTx(uint256{1}, 6));

        // A second batch carrying a transaction qualifies it on its own.
        auto const repeat = makeStoreBatch(v2, 2, 4, {txs[2]});
        store.add(repeat, now);
        store.addAck(repeat->digest, author.pk, 1, now, repeat->ledgerSeq);
        store.addAck(repeat->digest, v2.pk, 1, now, repeat->ledgerSeq);
        BEAST_EXPECT(store.positionTx(id(2), 6));

        // Resolved by a built ledger.
        std::vector<uint256> const applied{id(0)};
        store.resolve(6, applied, now);
        BEAST_EXPECT(!store.positionTx(id(0), 7));
        BEAST_EXPECT(store.positionTx(id(1), 7));

        // Dropped with its batch.
        store.resolve(5 + kTxBatchHoldLedgers + 1, {}, now);
        BEAST_EXPECT(!store.positionTx(id(1), 5 + kTxBatchHoldLedgers + 2));
        BEAST_EXPECT(store.positionTx(id(2), 5 + kTxBatchHoldLedgers + 2));
    }

    void
    testPositionCap()
    {
        testcase("A capped position takes whole batches in sealing ledger and digest order");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        constexpr std::size_t kBatches = 30;
        constexpr std::uint32_t kPerBatch = 1'000;
        // Sealed in ledgers 3 to 5, so the sealing ledger and then the digest order them.
        std::vector<std::shared_ptr<TxBatch const>> batches;
        batches.reserve(kBatches);
        for (std::uint32_t i = 0; i < kBatches; ++i)
        {
            batches.push_back(makeStoreBatch(
                author, i + 1, 5 - (i % 3), unsignedPayments(i * kPerBatch, kPerBatch)));
        }
        auto ordered = batches;
        std::ranges::sort(ordered, [](auto const& a, auto const& b) {
            return std::pair{a->ledgerSeq, a->digest} < std::pair{b->ledgerSeq, b->digest};
        });
        auto const fill = [&](TxBatchStore& store) {
            for (auto const& b : batches)
            {
                store.add(b, now);
                store.addAck(b->digest, author.pk, std::nullopt, now, b->ledgerSeq);
                store.addAck(b->digest, v2.pk, 1, now, b->ledgerSeq);
            }
        };
        auto const firstTx = [&ordered](std::size_t i) {
            return ordered[i]->txs.front()->getTransactionID();
        };
        std::span<std::shared_ptr<TxBatch const> const> const all{ordered};

        // Unbounded, as before the cap: every transaction of every batch.
        TxBatchStore unbounded{2};
        fill(unbounded);
        auto const every = positionIds(unbounded, 6);
        BEAST_EXPECTS(every.size() == kBatches * kPerBatch, std::to_string(every.size()));

        TxBatchStore store{2, 25'000};
        fill(store);
        auto const first = positionIds(store, 6);
        BEAST_EXPECTS(first.size() == 25'000, std::to_string(first.size()));
        BEAST_EXPECT(first == batchTxIds(all.first(25)));
        auto const counts = store.positionBatches(6);
        BEAST_EXPECTS(
            counts.selected == 25 && counts.skipped == 5,
            std::to_string(counts.selected) + " " + std::to_string(counts.skipped));
        // Batch 25 is in the position, batch 26 is not, so mustInclude never forces it in.
        BEAST_EXPECT(store.positionTx(firstTx(24), 6));
        BEAST_EXPECT(!store.positionTx(firstTx(25), 6));
        BEAST_EXPECT(!store.positionTx(ordered.back()->txs.back()->getTransactionID(), 6));

        // The next closing ledger, with the first 25 batches resolved, takes the other 5.
        store.resolve(6, first, now);
        auto const second = positionIds(store, 7);
        BEAST_EXPECTS(second.size() == 5'000, std::to_string(second.size()));
        BEAST_EXPECT(second == batchTxIds(all.subspan(25)));
        BEAST_EXPECT(store.positionTx(firstTx(25), 7));
        BEAST_EXPECT(!store.positionTx(firstTx(24), 7));
        auto const next = store.positionBatches(7);
        BEAST_EXPECTS(
            next.selected == 5 && next.skipped == 0,
            std::to_string(next.selected) + " " + std::to_string(next.skipped));

        // [tx_batch] max_position_txs reaches the node's store.
        auto cfg = batchConfig(true, {});
        cfg->txBatchMaxPositionTxs = 25'000;
        Env env{*this, std::move(cfg)};
        BEAST_EXPECT(env.app().getOverlay().txBatches().store().maxPositionTxs() == 25'000);
    }

    void
    testPositionCapRecomputes()
    {
        testcase("A capped position's selection follows certification and resolution");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2, 2'000};
        auto const a = makeStoreBatch(author, 1, 4, unsignedPayments(0, 1'000));
        auto const b = makeStoreBatch(author, 2, 4, unsignedPayments(1'000, 1'000));
        // Sealed before both, so it leads the selection once certified.
        auto const early = makeStoreBatch(author, 3, 3, unsignedPayments(2'000, 1'000));
        for (auto const& batch : {a, b, early})
        {
            store.add(batch, now);
            store.addAck(batch->digest, author.pk, std::nullopt, now, batch->ledgerSeq);
        }
        for (auto const& batch : {a, b})
            store.addAck(batch->digest, v2.pk, 1, now, batch->ledgerSeq);
        auto const idOf = [](std::shared_ptr<TxBatch const> const& batch) {
            return batch->txs.front()->getTransactionID();
        };
        BEAST_EXPECT(store.positionTx(idOf(a), 5) && store.positionTx(idOf(b), 5));
        BEAST_EXPECT(!store.positionTx(idOf(early), 5));
        BEAST_EXPECT(positionIds(store, 5).size() == 2'000);

        // Certifying the earlier batch moves the later of the other two out.
        auto const later = a->digest < b->digest ? b : a;
        auto const kept = later == a ? b : a;
        store.addAck(early->digest, v2.pk, 1, now, early->ledgerSeq);
        BEAST_EXPECT(store.positionTx(idOf(early), 5));
        BEAST_EXPECT(store.positionTx(idOf(kept), 5));
        BEAST_EXPECT(!store.positionTx(idOf(later), 5));
        auto const withEarly = positionIds(store, 5);
        std::vector<std::shared_ptr<TxBatch const>> const expected{early, kept};
        BEAST_EXPECT(withEarly == batchTxIds(expected));

        // Resolving half the selection's transactions makes room for the left-out batch.
        std::vector<uint256> const applied = batchTxIds(std::span{&early, 1});
        store.resolve(4, applied, now);
        BEAST_EXPECT(store.positionTx(idOf(later), 5));
        BEAST_EXPECT(!store.positionTx(idOf(early), 5));
        BEAST_EXPECT(positionIds(store, 5).size() == 2'000);
    }

    void
    testUnheldCount()
    {
        testcase("Certified batches not held count by the sealing ledger their acks name");
        using namespace std::chrono_literals;
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const v3 = makeKeys();
        auto const now = Clock::now();
        Env env{*this, envconfig()};
        auto const txs = payments(env, 6);
        TxBatchStore store{2};
        auto const certify = [&](std::shared_ptr<TxBatch const> const& b, LedgerIndex sealedIn) {
            store.addAck(b->digest, v2.pk, 2, now, sealedIn);
            store.addAck(b->digest, v3.pk, 3, now, sealedIn);
        };
        auto const eligible = makeStoreBatch(author, 1, 5, {txs[0]});
        certify(eligible, 5);
        auto const later = makeStoreBatch(author, 2, 6, {txs[1]});
        certify(later, 6);
        // Held, rejected, or not certified: not counted.
        auto const held = makeStoreBatch(author, 3, 5, {txs[2]});
        certify(held, 5);
        store.add(held, now);
        auto const rejected = makeStoreBatch(author, 4, 5, {txs[3]});
        certify(rejected, 5);
        store.reject(rejected->digest, now);
        auto const single = makeStoreBatch(v2, 1, 5, {txs[4]});
        store.addAck(single->digest, v2.pk, 2, now, 5);

        BEAST_EXPECT(store.unheld(5) == 0);
        BEAST_EXPECT(store.unheld(6) == 1);
        BEAST_EXPECT(store.unheld(7) == 2);

        // A copy being checked still counts until it is held.
        auto const checking = makeStoreBatch(author, 5, 5, {txs[5]});
        BEAST_EXPECT(!store.arrived(checking->digest, author.pk, 1, now, 5));
        BEAST_EXPECT(store.addAck(checking->digest, v2.pk, 2, now, 5));
        BEAST_EXPECT(store.unheld(6) == 2);
        store.add(checking, now);
        BEAST_EXPECT(store.unheld(6) == 1);

        // Once held, a batch leaves the count.
        store.add(eligible, now);
        BEAST_EXPECT(store.unheld(6) == 0);
        BEAST_EXPECT(store.unheld(7) == 1);

        // A batch too old to enter a position is not counted.
        store.resolve(6 + kTxBatchHoldLedgers + 1, {}, now);
        BEAST_EXPECT(store.unheld(6 + kTxBatchHoldLedgers + 2) == 0);
    }

    void
    testSealLedgerFromAuthor()
    {
        testcase("The author's signed sealing ledger replaces the one acknowledgements named");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const v3 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2};
        uint256 const digest{7};
        // The first acknowledgement's sealing ledger stands against later ones.
        store.addAck(digest, v2.pk, 2, now, 9);
        BEAST_EXPECT(store.addAck(digest, v3.pk, 3, now, 4));
        BEAST_EXPECT(store.unheld(10) == 1);
        BEAST_EXPECT(store.unheld(5) == 0);
        store.arrived(digest, author.pk, 1, now, 4);
        BEAST_EXPECT(store.unheld(5) == 1);
        BEAST_EXPECT(store.unheld(4) == 0);
    }

    void
    testNoFetchWhileChecking()
    {
        testcase("A certified batch whose copy is being checked is not asked for");
        using namespace std::chrono_literals;
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto const v3 = makeKeys();
        auto const now = Clock::now();
        TxBatchStore store{2};
        uint256 const digest{11};
        BEAST_EXPECT(!store.arrived(digest, author.pk, 1, now, 5));
        BEAST_EXPECT(store.addAck(digest, v2.pk, 2, now, 5));
        BEAST_EXPECT(store.certified(digest) && !store.held(digest));
        BEAST_EXPECT(!store.ask(digest, now, 250ms));
        BEAST_EXPECT(store.toFetch(now + 1s, 250ms).empty());
        // A copy that fails its check is rejected, and never asked for.
        store.reject(digest, now);
        BEAST_EXPECT(store.toFetch(now + 2s, 250ms).empty());

        // Without a copy, the certified batch is asked for.
        uint256 const missing{12};
        store.addAck(missing, v2.pk, 2, now, 5);
        BEAST_EXPECT(store.addAck(missing, v3.pk, 3, now, 5));
        BEAST_EXPECT(store.ask(missing, now, 250ms));
    }

    //--------------------------------------------------------------------------
    // TxBatches over CapturePeers

    void
    testConfig()
    {
        testcase("[tx_batch] parses and rejects values out of range");
        auto parse = [](std::string const& body) {
            Config c;
            c.loadFromString("[tx_batch]\n" + body);
            return c;
        };
        auto const c = parse("enable=1\nseal_ms=20\nseal_txs=500\ncertify_acks=3\n");
        BEAST_EXPECT(c.txBatchEnable);
        BEAST_EXPECT(c.txBatchSealInterval == std::chrono::milliseconds{20});
        BEAST_EXPECT(c.txBatchSealTxs == 500);
        BEAST_EXPECT(c.txBatchCertifyAcks == 3);
        Config const d;
        BEAST_EXPECT(!d.txBatchEnable && d.txBatchSealTxs == kTxBatchMaxTxs);
        BEAST_EXPECT(d.txBatchMaxPositionTxs == 0);
        for (std::size_t const good : {0UZ, 2'000UZ, 25'000UZ, 1'000'000UZ})
        {
            auto const e = parse("max_position_txs=" + std::to_string(good) + "\n");
            BEAST_EXPECT(e.txBatchMaxPositionTxs == good);
        }
        for (auto const* bad :
             {"seal_ms=0\n",
              "seal_ms=1001\n",
              "seal_txs=0\n",
              "seal_txs=2001\n",
              "certify_acks=-1\n",
              "max_position_txs=1999\n",
              "max_position_txs=1000001\n",
              "max_position_txs=-1\n",
              "max_position_txs=many\n"})
        {
            bool threw = false;
            try
            {
                parse(bad);
            }
            catch (std::exception const&)
            {
                threw = true;
            }
            BEAST_EXPECTS(threw, bad);
        }
    }

    void
    testSealing()
    {
        testcase("A validator seals admitted transactions on the timer or at the seal size");
        Env env{*this, batchConfig(true, {}, 3)};
        auto const txs = payments(env, 5);
        auto& batches = env.app().getOverlay().txBatches();
        BEAST_EXPECT(batches.authoring());
        auto const peer = makeBatchPeer(env);
        auto const legacy = makeCapturePeer(env);

        batches.admit(txs[0]);
        batches.admit(txs[1]);
        // Admitting a transaction twice queues it once.
        batches.admit(txs[1]);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH).empty());

        batches.tick();
        env.app().getJobQueue().rendezvous();
        auto sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 1))
        {
            auto const& m = sent.front();
            BEAST_EXPECT(m.transactions_size() == 2);
            PublicKey const author{makeSlice(m.authorkey())};
            BEAST_EXPECT(author == env.app().getValidationPublicKey());
            BEAST_EXPECT(m.ledgerseq() == env.current()->seq());
            BEAST_EXPECT(!m.fetched());
            auto const digest = digestOf(m);
            BEAST_EXPECT(verifyDigest(author, digest, makeSlice(m.signature()), false));
            BEAST_EXPECT(batches.store().held(digest));
        }
        BEAST_EXPECT(sentOf<protocol::TMTxBatch>(*legacy, protocol::mtTX_BATCH).empty());

        // Three queued seal at once, without the timer, with the next sequence.
        batches.admit(txs[2]);
        batches.admit(txs[3]);
        batches.admit(txs[4]);
        env.app().getJobQueue().rendezvous();
        sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 2))
        {
            BEAST_EXPECT(sent[1].transactions_size() == 3);
            BEAST_EXPECT(sent[1].sequence() == sent[0].sequence() + 1);
        }
        // Nothing queued, nothing sealed.
        batches.tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH).size() == 2);
    }

    void
    testSealAfterConsensus()
    {
        testcase("Batches sealed after a ledger reached consensus name the ledger after it");
        Env env{*this, batchConfig(true, {}, 3, 1)};
        auto const txs = payments(env, 2);
        auto& batches = env.app().getOverlay().txBatches();
        auto const peer = makeBatchPeer(env);
        auto const building = env.current()->seq();

        batches.admit(txs[0]);
        batches.tick();
        env.app().getJobQueue().rendezvous();
        batches.consensusReached(building);
        batches.admit(txs[1]);
        batches.tick();
        env.app().getJobQueue().rendezvous();

        auto const sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 2))
        {
            BEAST_EXPECT(sent[0].ledgerseq() == building);
            BEAST_EXPECT(sent[1].ledgerseq() == building + 1);
            auto const& store = batches.store();
            BEAST_EXPECT(store.positionTx(txs[0]->getTransactionID(), building + 1));
            BEAST_EXPECT(!store.positionTx(txs[1]->getTransactionID(), building + 1));
        }
    }

    void
    testAckOnReceive()
    {
        testcase("A validator holds a checked batch and acknowledges it to batch peers");
        auto const author = makeKeys();
        Env env{*this, batchConfig(true, {author.pk})};
        auto const txs = payments(env, 2);
        auto const peer = makeBatchPeer(env);
        auto const other = makeBatchPeer(env);
        auto const legacy = makeCapturePeer(env);
        auto const m = makeWireBatch(
            author, 1, env.current()->seq(), {serialized(*txs[0]), serialized(*txs[1])});
        auto const digest = digestOf(*m);

        peer->onMessage(m);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(peer->feeCharge() == resource::kFeeTrivialPeer);
        auto& store = env.app().getOverlay().txBatches().store();
        BEAST_EXPECT(store.held(digest));
        // The author's acknowledgement is implied by its signature, this node's makes two.
        BEAST_EXPECT(store.certified(digest));
        for (auto const& p : {peer, other})
        {
            auto const acks = sentOf<protocol::TMBatchAck>(*p, protocol::mtBATCH_ACK);
            if (BEAST_EXPECT(acks.size() == 1))
            {
                auto const& a = acks.front();
                BEAST_EXPECT(uint256::fromRaw(a.digest()) == digest);
                PublicKey const signer{makeSlice(a.validatorkey())};
                BEAST_EXPECT(signer == env.app().getValidationPublicKey());
                // The acknowledgement names the batch's sealing ledger and signs it.
                BEAST_EXPECT(a.ledgerseq() == m->ledgerseq());
                BEAST_EXPECT(verifyDigest(
                    signer,
                    txBatchAckDigest(digest, a.ledgerseq()),
                    makeSlice(a.signature()),
                    false));
            }
        }
        BEAST_EXPECT(sentOf<protocol::TMBatchAck>(*legacy, protocol::mtBATCH_ACK).empty());
        // A batched transaction is not relayed one by one to batch peers.
        BEAST_EXPECT(other->sentTransactions().empty());
    }

    void
    testRejected()
    {
        testcase("Forged, duplicate, equivocating, oversized and unnegotiated batches charge");
        auto const author = makeKeys();
        auto const forger = makeKeys();
        Env env{*this, batchConfig(true, {author.pk})};
        auto const txs = payments(env, 2);
        auto& store = env.app().getOverlay().txBatches().store();
        auto const seq = env.current()->seq();

        {
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(author, 1, seq, {serialized(*txs[0])}, forger);
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(peer->feeCharge() == resource::kFeeInvalidSignature);
            BEAST_EXPECT(!store.held(digestOf(*m)));
            BEAST_EXPECT(sentOf<protocol::TMBatchAck>(*peer, protocol::mtBATCH_ACK).empty());
        }
        {
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(author, 2, seq, {serialized(*txs[0])});
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(store.held(digestOf(*m)));
            auto const again = makeBatchPeer(env);
            again->onMessage(m);
            BEAST_EXPECT(again->feeCharge() == resource::kFeeUselessData);
        }
        {
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(author, 2, seq, {serialized(*txs[1])});
            peer->onMessage(m);
            BEAST_EXPECT(peer->feeCharge() == resource::kFeeInvalidSignature);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(!store.held(digestOf(*m)));
        }
        {
            auto const peer = makeBatchPeer(env);
            std::vector<std::string> const raws(kTxBatchMaxTxs + 1, std::string{"\x01\x02"});
            peer->onMessage(makeWireBatch(author, 3, seq, raws));
            BEAST_EXPECT(peer->feeCharge() == resource::kFeeInvalidData);
        }
        {
            auto const legacy = makeCapturePeer(env);
            auto const m = makeWireBatch(author, 4, seq, {serialized(*txs[1])});
            legacy->onMessage(m);
            BEAST_EXPECT(legacy->feeCharge() == resource::kFeeMalformedRequest);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(!store.held(digestOf(*m)));
        }
        {
            // A transaction with a bad signature condemns the batch.
            auto const peer = makeBatchPeer(env);
            auto bad = serialized(*txs[1]);
            bad[bad.size() - 3] ^= 0x01;
            auto const m = makeWireBatch(author, 5, seq, {bad});
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(
                charged(*peer, resource::kFeeInvalidSignature) ||
                charged(*peer, resource::kFeeInvalidData));
            BEAST_EXPECT(!store.held(digestOf(*m)));
            BEAST_EXPECT(sentOf<protocol::TMBatchAck>(*peer, protocol::mtBATCH_ACK).empty());
        }
        {
            // An author outside the UNL is not held.
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(forger, 1, seq, {serialized(*txs[1])});
            peer->onMessage(m);
            BEAST_EXPECT(peer->feeCharge() == resource::kFeeUselessData);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(!store.held(digestOf(*m)));
        }
    }

    void
    testFetchOnMiss()
    {
        testcase("A certified batch this node lacks is fetched from an acknowledger");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(false, {author.pk, v2.pk})};
        auto const txs = payments(env, 2);
        auto& batches = env.app().getOverlay().txBatches();
        auto const authorPeer = makeBatchPeer(env);
        auto const ackPeer = makeBatchPeer(env);
        auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
        auto const digest = digestOf(*m);

        // The author's acknowledgement alone does not certify the batch.
        authorPeer->onMessage(makeAck(author, digest, m->ledgerseq()));
        BEAST_EXPECT(authorPeer->feeCharge() == resource::kFeeTrivialPeer);
        BEAST_EXPECT(!batches.store().certified(digest));
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*authorPeer, protocol::mtGET_TX_BATCHES).empty());

        ackPeer->onMessage(makeAck(v2, digest, m->ledgerseq()));
        BEAST_EXPECT(batches.store().certified(digest));
        BEAST_EXPECT(!batches.store().held(digest));
        auto const asks = sentOf<protocol::TMGetTxBatches>(*ackPeer, protocol::mtGET_TX_BATCHES);
        if (BEAST_EXPECT(asks.size() == 1) && BEAST_EXPECT(asks.front().digests_size() == 1))
            BEAST_EXPECT(uint256::fromRaw(asks.front().digests(0)) == digest);

        // A forged acknowledgement is charged and not counted.
        auto const forger = makeKeys();
        auto forged = makeAck(v2, digest, m->ledgerseq());
        auto const badSig =
            signDigest(forger.pk, forger.sk, txBatchAckDigest(digest, m->ledgerseq()));
        forged->set_signature(badSig.data(), badSig.size());
        auto const third = makeBatchPeer(env);
        third->onMessage(forged);
        BEAST_EXPECT(third->feeCharge() == resource::kFeeInvalidSignature);
        // So is one naming another sealing ledger than the one its validator signed.
        auto moved = makeAck(v2, digest, m->ledgerseq());
        moved->set_ledgerseq(m->ledgerseq() + 1);
        auto const fourth = makeBatchPeer(env);
        fourth->onMessage(moved);
        BEAST_EXPECT(fourth->feeCharge() == resource::kFeeInvalidSignature);

        // Known only from acknowledgements, the batch counts by the sealing ledger they name.
        BEAST_EXPECT(batches.store().unheld(m->ledgerseq() + 1) == 1);
        BEAST_EXPECT(batches.store().unheld(m->ledgerseq()) == 0);

        // The reply is held; a node that is not a validator does not acknowledge.
        m->set_fetched(true);
        ackPeer->onMessage(m);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(ackPeer->feeCharge() == resource::kFeeTrivialPeer);
        BEAST_EXPECT(batches.store().held(digest));
        BEAST_EXPECT(batches.store().unheld(m->ledgerseq() + 1) == 0);
        BEAST_EXPECT(sentOf<protocol::TMBatchAck>(*ackPeer, protocol::mtBATCH_ACK).empty());
        // A fetched reply teaches no author peer, so routing still reaches every batch peer.
        auto const routed = batches.route(*txs[1], {authorPeer, ackPeer});
        BEAST_EXPECT(routed.size() == 2);
    }

    // The value of `key` in a `txbatches` Perf line.
    static std::uint64_t
    statOf(std::string const& stats, std::string const& key)
    {
        auto const at = stats.find(key + '=');
        if (at == std::string::npos)
            return 0;
        return std::stoull(stats.substr(at + key.size() + 1));
    }

    // What a node did with two valid acknowledgements certifying a batch it does not hold.
    struct AckOutcome
    {
        std::uint64_t acksReceived = 0;
        bool certified = false;
        std::size_t asks = 0;
        // The input of RCLConsensus::Adaptor::positionPending, K10's close wait.
        std::size_t unheld = 0;
        bool heldOnPush = false;
    };

    AckOutcome
    ackUnheld(Env& env, KeyPair const& author, KeyPair const& v2)
    {
        auto const txs = payments(env, 1);
        auto& batches = env.app().getOverlay().txBatches();
        auto const authorPeer = makeBatchPeer(env);
        auto const ackPeer = makeBatchPeer(env);
        auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
        auto const digest = digestOf(*m);
        batches.takeStats();

        authorPeer->onMessage(makeAck(author, digest, m->ledgerseq()));
        ackPeer->onMessage(makeAck(v2, digest, m->ledgerseq()));
        BEAST_EXPECT(authorPeer->feeCharge() == resource::kFeeTrivialPeer);
        BEAST_EXPECT(ackPeer->feeCharge() == resource::kFeeTrivialPeer);
        AckOutcome out{
            .acksReceived = statOf(batches.takeStats(), "acks_recv"),
            .certified = batches.store().certified(digest),
            .asks =
                sentOf<protocol::TMGetTxBatches>(*authorPeer, protocol::mtGET_TX_BATCHES).size() +
                sentOf<protocol::TMGetTxBatches>(*ackPeer, protocol::mtGET_TX_BATCHES).size(),
            .unheld = batches.store().unheld(m->ledgerseq() + 1)};

        authorPeer->onMessage(m);
        env.app().getJobQueue().rendezvous();
        out.heldOnPush = batches.store().held(digest);
        return out;
    }

    void
    testCheckModeIgnoresAcks()
    {
        testcase("tx_relay check: a non-author ignores acknowledgements and holds pushed batches");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto cfg = batchConfig(false, {author.pk, v2.pk});
        cfg->txRelayMode = TxRelayMode::Check;
        Env env{*this, std::move(cfg)};
        auto const out = ackUnheld(env, author, v2);
        BEAST_EXPECTS(out.acksReceived == 0, std::to_string(out.acksReceived));
        BEAST_EXPECT(!out.certified);
        BEAST_EXPECTS(out.asks == 0, std::to_string(out.asks));
        // No certified batch it lacks, so its close never waits for one.
        BEAST_EXPECTS(out.unheld == 0, std::to_string(out.unheld));
        BEAST_EXPECT(out.heldOnPush);
    }

    void
    testApplyModeTakesAcks()
    {
        testcase("tx_relay apply: a non-author counts acknowledgements and fetches the batch");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto cfg = batchConfig(false, {author.pk, v2.pk});
        cfg->txRelayMode = TxRelayMode::Apply;
        Env env{*this, std::move(cfg)};
        auto const out = ackUnheld(env, author, v2);
        BEAST_EXPECTS(out.acksReceived == 2, std::to_string(out.acksReceived));
        BEAST_EXPECT(out.certified);
        BEAST_EXPECTS(out.asks == 1, std::to_string(out.asks));
        BEAST_EXPECTS(out.unheld == 1, std::to_string(out.unheld));
        BEAST_EXPECT(out.heldOnPush);
    }

    void
    testAuthorTakesAcks()
    {
        testcase("tx_relay check: an author counts acknowledgements and fetches the batch");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto cfg = batchConfig(true, {author.pk, v2.pk});
        cfg->txRelayMode = TxRelayMode::Check;
        Env env{*this, std::move(cfg)};
        auto const out = ackUnheld(env, author, v2);
        BEAST_EXPECTS(out.acksReceived == 2, std::to_string(out.acksReceived));
        BEAST_EXPECT(out.certified);
        BEAST_EXPECTS(out.asks == 1, std::to_string(out.asks));
        BEAST_EXPECTS(out.unheld == 1, std::to_string(out.unheld));
        BEAST_EXPECT(out.heldOnPush);
    }

    void
    testNoFetchWhileCheckQueued()
    {
        testcase("An acknowledgement does not ask for a batch whose copy waits for its check");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        auto cfg = batchConfig(false, {author.pk, v2.pk});
        cfg->workers = 1;
        Env env{*this, std::move(cfg)};
        auto const txs = payments(env, 1);
        auto& batches = env.app().getOverlay().txBatches();
        auto const authorPeer = makeBatchPeer(env);
        auto const ackPeer = makeBatchPeer(env);
        auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
        auto const digest = digestOf(*m);

        // The only worker is busy, so the batch's check waits in the job queue.
        std::promise<void> release;
        std::promise<void> started;
        env.app().getJobQueue().addJob(
            JtAdmin, "BusyWorker", [busy = release.get_future().share(), &started] {
                started.set_value();
                busy.wait();
            });
        started.get_future().wait();
        authorPeer->onMessage(m);
        ackPeer->onMessage(makeAck(v2, digest, m->ledgerseq()));
        BEAST_EXPECT(batches.store().certified(digest));
        BEAST_EXPECT(!batches.store().held(digest));
        BEAST_EXPECT(batches.store().unheld(m->ledgerseq() + 1) == 1);
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*ackPeer, protocol::mtGET_TX_BATCHES).empty());

        release.set_value();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(batches.store().held(digest));
        BEAST_EXPECT(batches.store().unheld(m->ledgerseq() + 1) == 0);
        batches.tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*ackPeer, protocol::mtGET_TX_BATCHES).empty());
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*authorPeer, protocol::mtGET_TX_BATCHES).empty());
    }

    void
    testFetchChunks()
    {
        testcase("A tick requests missing certified batches in chunks of at most 64 digests");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(false, {author.pk, v2.pk})};
        auto& batches = env.app().getOverlay().txBatches();
        auto const peerA = makeBatchPeer(env);
        auto const peerB = makeBatchPeer(env);

        constexpr std::size_t kMissing = 150;
        std::set<uint256> missing;
        auto const now = TxBatchStore::Clock::now();
        for (std::size_t i = 0; i < kMissing; ++i)
        {
            uint256 const digest{1000 + i};
            missing.insert(digest);
            batches.store().addAck(digest, author.pk, peerA->id(), now, env.current()->seq());
            batches.store().addAck(digest, v2.pk, peerB->id(), now, env.current()->seq());
            BEAST_EXPECT(batches.store().certified(digest));
        }

        batches.tick();
        env.app().getJobQueue().rendezvous();

        std::set<uint256> requested;
        std::size_t requests = 0;
        for (auto const& peer : {peerA, peerB})
        {
            for (auto const& req :
                 sentOf<protocol::TMGetTxBatches>(*peer, protocol::mtGET_TX_BATCHES))
            {
                ++requests;
                BEAST_EXPECT(req.digests_size() > 0);
                BEAST_EXPECT(req.digests_size() <= 64);
                for (auto const& d : req.digests())
                    requested.insert(uint256::fromRaw(d));
            }
        }
        BEAST_EXPECT(requests >= 3);
        BEAST_EXPECT(requested == missing);
    }

    void
    testServeFetch()
    {
        testcase("A node answers a batch request with the batches it holds");
        auto const author = makeKeys();
        Env env{*this, batchConfig(false, {author.pk})};
        auto const txs = payments(env, 1);
        auto const from = makeBatchPeer(env);
        auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
        from->onMessage(m);
        env.app().getJobQueue().rendezvous();

        auto const asker = makeBatchPeer(env);
        auto req = std::make_shared<protocol::TMGetTxBatches>();
        auto const digest = digestOf(*m);
        req->add_digests(digest.data(), digest.size());
        uint256 const unknown{42};
        req->add_digests(unknown.data(), unknown.size());
        asker->onMessage(req);
        env.app().getJobQueue().rendezvous();
        auto const replies = sentOf<protocol::TMTxBatch>(*asker, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(replies.size() == 1))
        {
            BEAST_EXPECT(replies.front().fetched());
            BEAST_EXPECT(digestOf(replies.front()) == digest);
            BEAST_EXPECT(replies.front().signature() == m->signature());
        }

        // A digest named many times in one request is served once.
        auto repeat = std::make_shared<protocol::TMGetTxBatches>();
        for (int i = 0; i < 64; ++i)
            repeat->add_digests(digest.data(), digest.size());
        asker->onMessage(repeat);
        env.app().getJobQueue().rendezvous();
        auto const again = sentOf<protocol::TMTxBatch>(*asker, protocol::mtTX_BATCH);
        BEAST_EXPECTS(again.size() == 2, std::to_string(again.size()));
    }

    void
    testRejectedNotFetched()
    {
        testcase("A certified batch this node rejected is asked for once");
        using namespace std::chrono_literals;
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(false, {author.pk, v2.pk})};
        auto const txs = payments(env, 2);
        auto& store = env.app().getOverlay().txBatches().store();
        auto const seq = env.current()->seq();
        // A ledger built past seq + kTxBatchHoldLedgers makes a batch sealed at seq stale.
        LedgerIndex const built = seq + kTxBatchHoldLedgers + 1;
        store.resolve(built, {}, Clock::now());

        auto bad = serialized(*txs[1]);
        bad[bad.size() - 3] ^= 0x01;
        auto const stale = makeWireBatch(author, 1, seq, {serialized(*txs[0])});
        auto const broken = makeWireBatch(author, 2, built, {bad});
        auto const peer = makeBatchPeer(env);
        for (auto const& m : {stale, broken})
        {
            auto const digest = digestOf(*m);
            peer->onMessage(makeAck(author, digest, m->ledgerseq()));
            peer->onMessage(makeAck(v2, digest, m->ledgerseq()));
            BEAST_EXPECT(store.certified(digest));
            m->set_fetched(true);
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(!store.held(digest));
        }
        // Each was asked for once, on certification, and is not asked for again.
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*peer, protocol::mtGET_TX_BATCHES).size() == 2);
        auto const later = Clock::now() + 1s;
        BEAST_EXPECT(store.toFetch(later, 250ms).empty());
        BEAST_EXPECT(!store.ask(digestOf(*stale), later + 1s, 250ms));
        BEAST_EXPECT(!store.ask(digestOf(*broken), later + 1s, 250ms));
    }

    void
    testFetchedEquivocation()
    {
        testcase("An equivocating batch charges its sender, not the peer answering a fetch");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(false, {author.pk, v2.pk})};
        auto const txs = payments(env, 3);
        auto& store = env.app().getOverlay().txBatches().store();
        auto const seq = env.current()->seq();

        auto const authorPeer = makeBatchPeer(env);
        auto const first = makeWireBatch(author, 1, seq, {serialized(*txs[0])});
        authorPeer->onMessage(first);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(store.held(digestOf(*first)));

        // Other validators certified a second batch with the same sequence; this node asks for it.
        auto const second = makeWireBatch(author, 1, seq, {serialized(*txs[1])});
        auto const digest = digestOf(*second);
        auto const responder = makeBatchPeer(env);
        responder->onMessage(makeAck(author, digest, second->ledgerseq()));
        responder->onMessage(makeAck(v2, digest, second->ledgerseq()));
        BEAST_EXPECT(
            sentOf<protocol::TMGetTxBatches>(*responder, protocol::mtGET_TX_BATCHES).size() == 1);
        second->set_fetched(true);
        responder->onMessage(second);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(responder->feeCharge() == resource::kFeeTrivialPeer);
        BEAST_EXPECT(!charged(*responder, resource::kFeeInvalidSignature));
        BEAST_EXPECT(!store.held(digest));

        // A fetched copy this node did not ask for came from its author.
        auto const third = makeWireBatch(author, 1, seq, {serialized(*txs[2])});
        third->set_fetched(true);
        auto const sender = makeBatchPeer(env);
        sender->onMessage(third);
        BEAST_EXPECT(sender->feeCharge() == resource::kFeeInvalidSignature);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(!store.held(digestOf(*third)));
    }

    void
    testAuthorRelay()
    {
        testcase("A validator batches a relayed transaction instead of relaying it to batch peers");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 1);
        auto const hub = makeBatchPeer(env);
        auto const other = makeBatchPeer(env);
        auto const legacy = makeCapturePeer(env);
        auto const raw = serialized(*txs[0]);
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(raw);
        hub->onMessage(msg);
        env.app().getJobQueue().rendezvous();
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();

        BEAST_EXPECT(other->sentTransactions().empty());
        BEAST_EXPECTS(
            legacy->sentTransactions().size() == 1,
            std::to_string(legacy->sentTransactions().size()));
        auto const batches = sentOf<protocol::TMTxBatch>(*other, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(batches.size() == 1) &&
            BEAST_EXPECT(batches.front().transactions_size() == 1))
            BEAST_EXPECT(batches.front().transactions(0) == raw);
    }

    void
    testHubRoute()
    {
        testcase("A node that does not author sends a client transaction to one batch author");
        auto const a = makeKeys();
        auto const b = makeKeys();
        Env env{*this, batchConfig(false, {a.pk, b.pk})};
        auto const txs = payments(env, 3);
        auto const peerA = makeBatchPeer(env);
        auto const peerB = makeBatchPeer(env);
        auto const hub = makeBatchPeer(env);
        auto const legacy = makeCapturePeer(env);
        auto& batches = env.app().getOverlay().txBatches();
        BEAST_EXPECT(!batches.authoring());

        // No author known yet: every batch peer gets it.
        auto const all = batches.route(*txs[1], {peerA, peerB, hub});
        BEAST_EXPECT(all.size() == 3);

        // Batches arriving straight from their authors teach the route.
        auto const seq = env.current()->seq();
        peerA->onMessage(makeWireBatch(a, 1, seq, {serialized(*txs[0])}));
        peerB->onMessage(makeWireBatch(b, 1, seq, {serialized(*txs[0])}));
        env.app().getJobQueue().rendezvous();

        std::string reason;
        auto tx = std::make_shared<Transaction>(txs[1], reason, env.app());
        env.app().getOPs().processTransaction(tx, false, true, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();
        auto const id = txs[1]->getTransactionID();
        auto const relayed = [&id](CapturePeer const& p) {
            std::size_t n = 0;
            for (auto const& t : p.sentTransactions())
            {
                SerialIter sit(makeSlice(t.rawtransaction()));
                if (STTx{sit}.getTransactionID() == id)
                    ++n;
            }
            return n;
        };
        BEAST_EXPECTS(
            relayed(*peerA) + relayed(*peerB) == 1,
            std::to_string(relayed(*peerA)) + " " + std::to_string(relayed(*peerB)));
        BEAST_EXPECT(relayed(*hub) == 0);
        BEAST_EXPECTS(relayed(*legacy) == 1, std::to_string(relayed(*legacy)));
        // The same account always reaches the same author; a batched transaction reaches none.
        BEAST_EXPECT(batches.route(*txs[0], {peerA, peerB, hub}).empty());
        auto const first = batches.route(*txs[1], {peerA, peerB, hub});
        auto const second = batches.route(*txs[2], {peerA, peerB, hub});
        if (BEAST_EXPECT(first.size() == 1) && BEAST_EXPECT(second.size() == 1))
            BEAST_EXPECT(first.front() == second.front());
    }

    // The submit RPC's result for `stx`.
    static json::Value
    submit(Env& env, STTx const& stx)
    {
        return env.rpc("submit", strHex(stx.getSerializer().slice()))[jss::result];
    }

    void
    testValidatorRelayedSkipsOpenLedger()
    {
        testcase(
            "A validator batches a relayed transaction without applying it to its open ledger");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 1);
        auto const hub = makeBatchPeer(env);
        auto const other = makeBatchPeer(env);
        auto const before = env.current()->txCount();
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(serialized(*txs[0]));
        hub->onMessage(msg);
        env.app().getJobQueue().rendezvous();

        auto const id = txs[0]->getTransactionID();
        BEAST_EXPECT(!env.current()->txExists(id));
        BEAST_EXPECT(env.current()->txCount() == before);
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        auto const sent = sentOf<protocol::TMTxBatch>(*other, protocol::mtTX_BATCH);
        BEAST_EXPECT(sent.size() == 1 && sent.front().transactions_size() == 1);

        // A relayed transaction that fails preflight is neither batched nor applied.
        auto bad = std::make_shared<protocol::TMTransaction>();
        bad->set_status(protocol::tsNEW);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const malformed = env.jt(pay(alice, bob, XRP(-1)), Seq(env.seq(alice) + 1)).stx;
        bad->set_rawtransaction(serialized(*malformed));
        hub->onMessage(bad);
        env.app().getJobQueue().rendezvous();
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(sentOf<protocol::TMTxBatch>(*other, protocol::mtTX_BATCH).size() == 1);
        BEAST_EXPECT(!env.current()->txExists(malformed->getTransactionID()));
    }

    void
    testValidatorBatchSkipsOpenLedger()
    {
        testcase("A validator holds a peer's batch without its open ledger; a hub applies it");
        auto const author = makeKeys();
        auto run = [&](bool asValidator) {
            Env env{*this, batchConfig(asValidator, {author.pk})};
            auto const txs = payments(env, 1);
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(env.app().getOverlay().txBatches().store().held(digestOf(*m)));
            return env.current()->txExists(txs[0]->getTransactionID());
        };
        BEAST_EXPECT(!run(true));
        BEAST_EXPECT(run(false));
    }

    void
    testValidatorClientSubmit()
    {
        testcase("A validator answers a client submit from one check and batches it");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 2);
        auto const peer = makeBatchPeer(env);
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.memoize(carol);

        auto result = submit(env, *txs[0]);
        BEAST_EXPECT(result[jss::engine_result] == "terQUEUED");
        BEAST_EXPECT(result[jss::accepted] == true);
        BEAST_EXPECT(result[jss::queued] == true);
        BEAST_EXPECT(result[jss::applied] == false);
        BEAST_EXPECT(result[jss::broadcast] == false);
        BEAST_EXPECT(result[jss::kept] == false);
        BEAST_EXPECT(!env.current()->txExists(txs[0]->getTransactionID()));
        // The next sequence is checked against the closed ledger, not the first submit.
        BEAST_EXPECT(submit(env, *txs[1])[jss::engine_result] == "terQUEUED");

        // Clearly failing submits are refused with their result and not batched.
        auto const past = env.jt(pay(alice, bob, XRP(1)), Seq(env.seq(alice) - 1)).stx;
        BEAST_EXPECT(submit(env, *past)[jss::engine_result] == "tefPAST_SEQ");
        auto const unfunded = env.jt(pay(carol, bob, XRP(1)), Seq(1)).stx;
        BEAST_EXPECT(submit(env, *unfunded)[jss::engine_result] == "terNO_ACCOUNT");
        auto const cheap = env.jt(pay(alice, bob, XRP(1)), Seq(env.seq(alice) + 2), Fee(1)).stx;
        BEAST_EXPECT(submit(env, *cheap)[jss::engine_result] == "telINSUF_FEE_P");

        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        auto const sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 1))
        {
            BEAST_EXPECT(sent.front().transactions_size() == 2);
            BEAST_EXPECT(sent.front().transactions(0) == serialized(*txs[0]));
        }
    }

    void
    testValidatorFailHardSubmit()
    {
        testcase("A validator applies a fail-hard client submit to its open ledger");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 1);
        auto const peer = makeBatchPeer(env);

        json::Value params;
        params[jss::tx_blob] = strHex(txs[0]->getSerializer().slice());
        params[jss::fail_hard] = true;
        auto const result = env.rpc("json", "submit", to_string(params))[jss::result];
        BEAST_EXPECT(result[jss::engine_result] == "tesSUCCESS");
        BEAST_EXPECT(result[jss::applied] == true);
        BEAST_EXPECT(env.current()->txExists(txs[0]->getTransactionID()));

        // A fail-hard submit that fails is neither kept nor relayed.
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const ahead = env.jt(pay(alice, bob, XRP(1)), Seq(env.seq(alice) + 3)).stx;
        params[jss::tx_blob] = strHex(ahead->getSerializer().slice());
        auto const failed = env.rpc("json", "submit", to_string(params))[jss::result];
        BEAST_EXPECT(failed[jss::engine_result] == "terPRE_SEQ");
        BEAST_EXPECT(failed[jss::applied] == false);
        BEAST_EXPECT(failed[jss::kept] == false);
        BEAST_EXPECT(failed[jss::broadcast] == false);

        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        // Only the applied submit reaches peers, through a batch.
        auto const sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 1))
        {
            BEAST_EXPECT(sent.front().transactions_size() == 1);
            BEAST_EXPECT(sent.front().transactions(0) == serialized(*txs[0]));
        }
    }

    void
    testResubmitAfterExpiry()
    {
        testcase("A validator batches a resubmit again once its batch expired outside a ledger");
        // This node's acknowledgement certifies its batch, so the batch holds the resubmit back.
        Env env{*this, batchConfig(true, {}, kTxBatchMaxTxs, 1)};
        auto const txs = payments(env, 1);
        auto const peer = makeBatchPeer(env);
        auto& batches = env.app().getOverlay().txBatches();
        auto const id = txs[0]->getTransactionID();

        BEAST_EXPECT(submit(env, *txs[0])[jss::engine_result] == "terQUEUED");
        batches.tick();
        env.app().getJobQueue().rendezvous();
        auto sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (!BEAST_EXPECT(sent.size() == 1))
            return;
        auto const first = digestOf(sent.front());
        BEAST_EXPECT(batches.store().pending(id));

        // A resubmit while its batch is held is not batched again.
        BEAST_EXPECT(submit(env, *txs[0])[jss::engine_result] == "terQUEUED");
        batches.tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH).size() == 1);

        // Ledgers built without it drop its batch.
        for (LedgerIndex i = 0; i <= kTxBatchHoldLedgers + 1; ++i)
            env.close();
        BEAST_EXPECT(!batches.store().held(first));
        BEAST_EXPECT(!batches.store().pending(id));
        BEAST_EXPECT(!env.closed()->txExists(id));

        BEAST_EXPECT(submit(env, *txs[0])[jss::engine_result] == "terQUEUED");
        batches.tick();
        env.app().getJobQueue().rendezvous();
        sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 2) && BEAST_EXPECT(sent[1].transactions_size() == 1))
            BEAST_EXPECT(sent[1].transactions(0) == serialized(*txs[0]));
    }

    void
    testConcurrentResubmit()
    {
        testcase("A resubmit racing a seal is batched once");
        // This node's acknowledgement certifies its batch, so the batch holds a resubmit back.
        Env env{*this, batchConfig(true, {}, kTxBatchMaxTxs, 1)};
        constexpr std::size_t kRounds = 400;
        constexpr std::size_t kPerRound = 25;
        constexpr std::size_t kResubmitThreads = 3;
        auto const txs = payments(env, kRounds * kPerRound);
        auto& batches = env.app().getOverlay().txBatches();
        auto const peer = makeBatchPeer(env);

        for (std::size_t round = 0; round < kRounds; ++round)
        {
            auto const first = txs.begin() + round * kPerRound;
            auto const last = first + kPerRound;
            for (auto it = first; it != last; ++it)
                batches.admit(*it);
            std::atomic<bool> sealed{false};
            std::vector<std::thread> resubmitThreads;
            resubmitThreads.reserve(kResubmitThreads);
            for (std::size_t t = 0; t < kResubmitThreads; ++t)
            {
                resubmitThreads.emplace_back([&] {
                    while (!sealed.load())
                    {
                        for (auto it = first; it != last; ++it)
                            batches.admit(*it);
                    }
                });
            }
            batches.tick();
            sealed = true;
            for (auto& t : resubmitThreads)
                t.join();
        }
        batches.tick();
        env.app().getJobQueue().rendezvous();

        std::set<uint256> digests;
        std::map<uint256, std::size_t> carried;
        for (auto const& m : sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH))
        {
            if (!digests.insert(digestOf(m)).second)
                continue;
            for (auto const& raw : m.transactions())
                ++carried[sha512Half(HashPrefix::TransactionId, makeSlice(raw))];
        }
        std::size_t duplicated = 0;
        for (auto const& tx : txs)
        {
            if (carried[tx->getTransactionID()] != 1)
                ++duplicated;
        }
        BEAST_EXPECT(duplicated == 0);
    }

    void
    testIdenticalBuild()
    {
        testcase("The agreed set builds the same ledger on a validator and a hub");
        auto const author = makeKeys();
        Env validatorEnv{*this, batchConfig(true, {author.pk})};
        Env hubEnv{*this, batchConfig(false, {author.pk})};
        auto const vTxs = payments(validatorEnv, 3);
        auto const hTxs = payments(hubEnv, 3);
        auto const vParent = validatorEnv.closed();
        auto const hParent = hubEnv.closed();
        if (!BEAST_EXPECT(vParent->header().hash == hParent->header().hash))
            return;

        std::vector<std::string> raws;
        raws.reserve(vTxs.size());
        for (auto const& tx : vTxs)
            raws.push_back(serialized(*tx));
        auto const m = makeWireBatch(author, 1, vParent->seq() + 1, raws);
        for (auto* env : {&validatorEnv, &hubEnv})
        {
            auto const peer = makeBatchPeer(*env);
            peer->onMessage(m);
            env->app().getJobQueue().rendezvous();
        }
        // Only the hub's open ledger holds them.
        BEAST_EXPECT(!validatorEnv.current()->txExists(vTxs[0]->getTransactionID()));
        BEAST_EXPECT(hubEnv.current()->txExists(hTxs[0]->getTransactionID()));

        auto build = [&](Env& env) {
            CanonicalTXSet set{uint256{7}};
            for (auto const& tx : vTxs)
                set.insert(tx);
            std::set<TxID> failed;
            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            return buildLedger(
                parent,
                parent->header().closeTime + parent->header().closeTimeResolution,
                true,
                parent->header().closeTimeResolution,
                env.app(),
                set,
                failed,
                env.journal);
        };
        auto const v = build(validatorEnv);
        auto const h = build(hubEnv);
        for (auto const& tx : vTxs)
            BEAST_EXPECT(v->txExists(tx->getTransactionID()));
        BEAST_EXPECT(v->header().hash == h->header().hash);
    }

    void
    testUncertifiedNotPending()
    {
        testcase("An uncertified batch does not stop its transaction being batched");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(true, {author.pk}, kTxBatchMaxTxs, 3)};
        auto const txs = payments(env, 1);
        auto const peer = makeBatchPeer(env);
        auto& batches = env.app().getOverlay().txBatches();
        auto const id = txs[0]->getTransactionID();
        auto const m = makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])});
        auto const digest = digestOf(*m);

        peer->onMessage(m);
        env.app().getJobQueue().rendezvous();
        // The author's and this node's acknowledgements are two of the three needed.
        BEAST_EXPECT(batches.store().held(digest));
        BEAST_EXPECT(!batches.store().certified(digest));
        BEAST_EXPECT(!batches.store().pending(id));

        batches.admit(txs[0]);
        batches.tick();
        env.app().getJobQueue().rendezvous();
        bool carried = false;
        for (auto const& b : sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH))
        {
            if (PublicKey{makeSlice(b.authorkey())} != env.app().getValidationPublicKey())
                continue;
            carried = carried || std::ranges::any_of(b.transactions(), [&](auto const& raw) {
                          return raw == serialized(*txs[0]);
                      });
        }
        BEAST_EXPECT(carried);

        // Certified, the author's batch holds the transaction.
        BEAST_EXPECT(
            batches.store().addAck(digest, v2.pk, peer->id(), Clock::now(), m->ledgerseq()));
        BEAST_EXPECT(batches.store().pending(id));
    }

    void
    testLedgerSeqWindow()
    {
        testcase("A batch sealed outside validated + 1 to open + 1 is rejected and charged");
        auto const author = makeKeys();
        auto const v2 = makeKeys();
        Env env{*this, batchConfig(true, {author.pk, v2.pk})};
        auto const txs = payments(env, 4);
        auto& store = env.app().getOverlay().txBatches().store();
        auto const open = env.current()->seq();
        auto const valid = env.app().getLedgerMaster().getValidLedgerIndex();

        struct Case
        {
            LedgerIndex ledgerSeq;
            bool held;
        };
        std::vector<Case> const cases{
            {.ledgerSeq = open + 10, .held = false},
            {.ledgerSeq = valid, .held = false},
            {.ledgerSeq = open + 1, .held = true},
        };
        std::uint64_t seq = 1;
        for (auto const& c : cases)
        {
            auto const peer = makeBatchPeer(env);
            auto const m = makeWireBatch(author, seq, c.ledgerSeq, {serialized(*txs[seq - 1])});
            ++seq;
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECTS(store.held(digestOf(*m)) == c.held, std::to_string(c.ledgerSeq));
            BEAST_EXPECT(
                peer->feeCharge() ==
                (c.held ? resource::kFeeTrivialPeer : resource::kFeeUselessData));
            BEAST_EXPECT(
                sentOf<protocol::TMBatchAck>(*peer, protocol::mtBATCH_ACK).size() ==
                (c.held ? 1u : 0u));
        }

        // A reply to this node's request is rejected without charging the peer that answered.
        auto const responder = makeBatchPeer(env);
        auto const m = makeWireBatch(author, seq, open + 10, {serialized(*txs[seq - 1])});
        auto const digest = digestOf(*m);
        responder->onMessage(makeAck(author, digest, m->ledgerseq()));
        responder->onMessage(makeAck(v2, digest, m->ledgerseq()));
        BEAST_EXPECT(store.requested(digest));
        m->set_fetched(true);
        responder->onMessage(m);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(!store.held(digest));
        BEAST_EXPECT(!charged(*responder, resource::kFeeUselessData));
    }

    void
    testServeFetchCap()
    {
        testcase("A batch request is answered with at most 4 MB of transactions, charged by size");
        auto const author = makeKeys();
        Env env{*this, batchConfig(false, {author.pk})};
        auto& store = env.app().getOverlay().txBatches().store();
        // One 600 kB transaction per batch: six fit in 4 MB, the seventh does not.
        auto const big = std::make_shared<STTx const>(ttACCOUNT_SET, [](STObject& obj) {
            obj.setAccountID(sfAccount, AccountID{1});
            obj.setFieldVL(sfDomain, Blob(600'000, 'a'));
        });
        auto const txBytes = serialized(*big).size();
        constexpr std::size_t kBatches = 8;
        auto req = std::make_shared<protocol::TMGetTxBatches>();
        for (std::uint64_t i = 1; i <= kBatches; ++i)
        {
            auto const batch = makeStoreBatch(author, i, env.current()->seq(), {big});
            BEAST_EXPECT(store.add(batch, Clock::now()) == TxBatchStore::Added::New);
            req->add_digests(batch->digest.data(), batch->digest.size());
        }

        auto const asker = makeBatchPeer(env);
        asker->onMessage(req);
        env.app().getJobQueue().rendezvous();
        auto const replies = sentOf<protocol::TMTxBatch>(*asker, protocol::mtTX_BATCH);
        std::size_t served = 0;
        for (auto const& r : replies)
        {
            for (auto const& raw : r.transactions())
                served += raw.size();
        }
        BEAST_EXPECTS(replies.size() == 6, std::to_string(replies.size()));
        BEAST_EXPECT(served == 6 * txBytes);
        BEAST_EXPECT(served <= megabytes(4));
        // The request's charge covers one megabyte; each further megabyte or part is charged.
        auto const charges = asker->charges();
        BEAST_EXPECTS(
            std::ranges::count(charges, resource::kFeeModerateBurdenPeer) == 3,
            std::to_string(charges.size()));
    }

    void
    testFeatureVersion()
    {
        testcase("Transaction batches negotiate as txbatch=2 only");
        Env env{*this, batchConfig(false, {})};
        BEAST_EXPECT(makeFeaturesRequestHeader(false, false, false, false, true) == "txbatch=2;");

        HttpRequestType v1;
        v1.insert("X-Protocol-Ctl", "txbatch=1");
        BEAST_EXPECT(makeFeaturesResponseHeader(v1, false, false, false, false, true).empty());
        auto const old = makeCapturePeer(env, std::nullopt, v1);
        BEAST_EXPECT(!old->supportsFeature(ProtocolFeature::TxBatch));

        HttpRequestType v2;
        v2.insert("X-Protocol-Ctl", "txbatch=2");
        BEAST_EXPECT(
            makeFeaturesResponseHeader(v2, false, false, false, false, true) == "txbatch=2;");
        BEAST_EXPECT(
            makeCapturePeer(env, std::nullopt, v2)->supportsFeature(ProtocolFeature::TxBatch));
    }

public:
    // `tx` as a peer TMTransaction.
    static std::shared_ptr<protocol::TMTransaction>
    txMessage(STTx const& tx)
    {
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(serialized(tx));
        return msg;
    }

    // How many relays of `id` `peer` was sent one by one.
    static std::size_t
    relaysOf(CapturePeer const& peer, uint256 const& id)
    {
        std::size_t n = 0;
        for (auto const& t : peer.sentTransactions())
        {
            SerialIter sit(makeSlice(t.rawtransaction()));
            if (STTx{sit}.getTransactionID() == id)
                ++n;
        }
        return n;
    }

    void
    testCheckModeHubRoutes()
    {
        testcase(
            "tx_relay check: a hub routes a peer transaction to one author without applying it");
        auto const a = makeKeys();
        auto const b = makeKeys();
        auto const store = std::make_shared<PerfLines::Store>();
        auto cfg = batchConfig(false, {a.pk, b.pk});
        cfg->txRelayMode = TxRelayMode::Check;
        Env env{*this, withPerfInfo(std::move(cfg)), std::make_unique<PerfLines>(store)};
        auto const txs = payments(env, 2);
        auto const peerA = makeBatchPeer(env);
        auto const peerB = makeBatchPeer(env);
        auto const from = makeBatchPeer(env);
        auto const seq = env.current()->seq();
        peerA->onMessage(makeWireBatch(a, 1, seq, {serialized(*txs[0])}));
        peerB->onMessage(makeWireBatch(b, 1, seq, {serialized(*txs[0])}));
        env.app().getJobQueue().rendezvous();
        store->clear();

        from->onMessage(txMessage(*txs[1]));
        env.app().getJobQueue().rendezvous();
        auto const id = txs[1]->getTransactionID();
        BEAST_EXPECTS(
            relaysOf(*peerA, id) + relaysOf(*peerB, id) == 1,
            std::to_string(relaysOf(*peerA, id)) + " " + std::to_string(relaysOf(*peerB, id)));
        BEAST_EXPECT(relaysOf(*from, id) == 0);
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
        BEAST_EXPECT(!env.current()->txExists(id));
    }

    void
    testCheckSubmitRoutes()
    {
        testcase(
            "tx_relay submit=check: a node that does not author routes a client submit to one "
            "author without applying it");
        auto const a = makeKeys();
        auto const b = makeKeys();
        auto const store = std::make_shared<PerfLines::Store>();
        Env env{
            *this,
            withPerfInfo(batchConfig(false, {a.pk, b.pk})),
            std::make_unique<PerfLines>(store)};
        auto const txs = payments(env, 2);
        env.app().config().txRelaySubmit = TxRelaySubmit::Check;
        auto const peerA = makeBatchPeer(env);
        auto const peerB = makeBatchPeer(env);
        auto const seq = env.current()->seq();
        peerA->onMessage(makeWireBatch(a, 1, seq, {serialized(*txs[0])}));
        peerB->onMessage(makeWireBatch(b, 1, seq, {serialized(*txs[0])}));
        env.app().getJobQueue().rendezvous();
        store->clear();

        auto const result = submit(env, *txs[1]);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(result[jss::engine_result] == "terQUEUED");
        BEAST_EXPECT(result[jss::broadcast] == true);
        auto const id = txs[1]->getTransactionID();
        BEAST_EXPECTS(
            relaysOf(*peerA, id) + relaysOf(*peerB, id) == 1,
            std::to_string(relaysOf(*peerA, id)) + " " + std::to_string(relaysOf(*peerB, id)));
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
        BEAST_EXPECT(!env.current()->txExists(id));
    }

    void
    testCheckSubmitValidatorBatches()
    {
        testcase("tx_relay submit=check: a batch validator batches a client submit, not relays it");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 1);
        env.app().config().txRelaySubmit = TxRelaySubmit::Check;
        auto const peer = makeBatchPeer(env);
        auto const legacy = makeCapturePeer(env);

        auto const result = submit(env, *txs[0]);
        BEAST_EXPECT(result[jss::engine_result] == "terQUEUED");
        BEAST_EXPECT(result[jss::broadcast] == false);
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(relaysOf(*legacy, txs[0]->getTransactionID()) == 0);
        auto const sent = sentOf<protocol::TMTxBatch>(*peer, protocol::mtTX_BATCH);
        if (BEAST_EXPECT(sent.size() == 1))
            BEAST_EXPECT(sent.front().transactions(0) == serialized(*txs[0]));
    }

    void
    testValidatorRefusesUnfunded()
    {
        testcase("A validator refuses an unfunded relayed transaction and client submit");
        Env env{*this, batchConfig(true, {})};
        auto const txs = payments(env, 1);
        auto const hub = makeBatchPeer(env);
        auto const other = makeBatchPeer(env);
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.memoize(carol);
        auto const seq = env.seq(alice);
        auto const overFee = Fee(XRP(20'000).value());

        hub->onMessage(txMessage(*env.jt(pay(carol, bob, XRP(1)), Seq(1)).stx));
        hub->onMessage(txMessage(*env.jt(pay(alice, bob, XRP(1)), Seq(seq), overFee).stx));
        env.app().getJobQueue().rendezvous();
        auto const poor = env.jt(pay(alice, bob, XRP(1)), Seq(seq + 1), overFee).stx;
        BEAST_EXPECT(submit(env, *poor)[jss::engine_result] == "terINSUF_FEE_B");

        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECTS(
            sentOf<protocol::TMTxBatch>(*other, protocol::mtTX_BATCH).empty(),
            std::to_string(sentOf<protocol::TMTxBatch>(*other, protocol::mtTX_BATCH).size()));
        BEAST_EXPECT(charged(*hub, resource::kFeeUselessData));
    }

    void
    testValidatorFreeValid()
    {
        testcase(
            "tx_relay free_valid=1: a validator charges nothing for a relayed transaction it "
            "batches");
        auto cfg = batchConfig(true, {});
        cfg->txRelayFreeValid = true;
        Env env{*this, std::move(cfg)};
        auto const txs = payments(env, 1);
        auto const hub = makeBatchPeer(env);
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.memoize(carol);
        auto const costSince = [&hub](std::size_t from) {
            auto const charges = hub->charges();
            std::int64_t cost = 0;
            for (auto i = from; i < charges.size(); ++i)
                cost += charges[i].cost();
            return cost;
        };

        hub->receive(protocol::mtTRANSACTION, txMessage(*txs[0]));
        env.app().getJobQueue().rendezvous();
        auto const admitted = hub->charges().size();
        BEAST_EXPECTS(costSince(0) == 0, std::to_string(costSince(0)));

        hub->receive(
            protocol::mtTRANSACTION, txMessage(*env.jt(pay(carol, bob, XRP(1)), Seq(1)).stx));
        env.app().getJobQueue().rendezvous();
        auto const refused = resource::kFeeTrivialPeer.cost() + resource::kFeeUselessData.cost();
        BEAST_EXPECTS(costSince(admitted) == refused, std::to_string(costSince(admitted)));
    }

    void
    testBatchedNotAppliedAgain()
    {
        testcase("A transaction a batch delivered is not applied again from a later peer copy");
        auto const author = makeKeys();
        auto const store = std::make_shared<PerfLines::Store>();
        Env env{
            *this,
            withPerfInfo(batchConfig(false, {author.pk})),
            std::make_unique<PerfLines>(store)};
        auto const txs = payments(env, 1);
        auto const peer = makeBatchPeer(env);
        auto const later = makeCapturePeer(env);
        auto const id = txs[0]->getTransactionID();
        peer->onMessage(makeWireBatch(author, 1, env.current()->seq(), {serialized(*txs[0])}));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.current()->txExists(id));
        store->clear();

        later->onMessage(txMessage(*txs[0]));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
    }

    void
    testCheckModeHubSkipsBatchApply()
    {
        testcase("tx_relay check: a hub holds a received batch without applying it; apply applies");
        auto const author = makeKeys();
        auto run = [&](TxRelayMode mode) {
            auto const store = std::make_shared<PerfLines::Store>();
            auto cfg = batchConfig(false, {author.pk});
            cfg->txRelayMode = mode;
            Env env{*this, withPerfInfo(std::move(cfg)), std::make_unique<PerfLines>(store)};
            auto const txs = payments(env, 2);
            auto const peer = makeBatchPeer(env);
            store->clear();
            auto const m = makeWireBatch(
                author, 1, env.current()->seq(), {serialized(*txs[0]), serialized(*txs[1])});
            peer->onMessage(m);
            env.app().getJobQueue().rendezvous();
            BEAST_EXPECT(env.app().getOverlay().txBatches().store().held(digestOf(*m)));
            auto const applied = std::ranges::count_if(txs, [&env](auto const& tx) {
                return env.current()->txExists(tx->getTransactionID());
            });
            return std::make_pair(applied, store->events("modify").size());
        };
        auto const [checkApplied, checkModifies] = run(TxRelayMode::Check);
        BEAST_EXPECTS(checkApplied == 0, std::to_string(checkApplied));
        BEAST_EXPECTS(checkModifies == 0, std::to_string(checkModifies));
        auto const [applyApplied, applyModifies] = run(TxRelayMode::Apply);
        BEAST_EXPECTS(applyApplied == 2, std::to_string(applyApplied));
        BEAST_EXPECTS(applyModifies >= 1, std::to_string(applyModifies));
    }

    void
    testCheckModeHubCachesHeld()
    {
        testcase("tx_relay check: a hub serves the set leaves of a batch it holds");
        auto const author = makeKeys();
        auto cfg = batchConfig(false, {author.pk});
        cfg->txRelayMode = TxRelayMode::Check;
        Env env{*this, std::move(cfg)};
        auto const txs = payments(env, 2);
        auto const peer = makeBatchPeer(env);
        auto const m = makeWireBatch(
            author, 1, env.current()->seq(), {serialized(*txs[0]), serialized(*txs[1])});
        peer->onMessage(m);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.app().getOverlay().txBatches().store().held(digestOf(*m)));

        ConsensusTransSetSF const sf(env.app(), env.app().getTempNodeCache());
        for (auto const& tx : txs)
        {
            auto const id = tx->getTransactionID();
            BEAST_EXPECT(env.app().getMasterTransaction().fetchFromCache(id));
            auto const leaf = sf.getNode(SHAMapHash{id});
            BEAST_EXPECT(leaf && sha512Half(makeSlice(*leaf)) == id);
            BEAST_EXPECT(!env.current()->txExists(id));
        }
    }

    // alice pays bob `amount` drops at Sequence `seq`, paying `fee` drops.
    static std::shared_ptr<STTx const>
    payAt(Env& env, std::uint32_t seq, std::uint64_t fee, std::int64_t amount)
    {
        return env.jt(pay(Account{"alice"}, Account{"bob"}, drops(amount)), Seq(seq), Fee(fee)).stx;
    }

    // The transactions of every sealed batch `peer` was sent, in order.
    static std::vector<std::string>
    batchedTo(CapturePeer const& peer)
    {
        std::vector<std::string> out;
        for (auto const& b : sentOf<protocol::TMTxBatch>(peer, protocol::mtTX_BATCH))
        {
            for (auto const& raw : b.transactions())
                out.push_back(raw);
        }
        return out;
    }

    void
    testValidatorSeqBoundRelayed()
    {
        testcase("A validator admits one relayed transaction per sequence at no higher fee");
        Env env{*this, batchConfig(true, {})};
        payments(env, 0);
        auto const hub = makeBatchPeer(env);
        auto const second = makeBatchPeer(env);
        auto const other = makeBatchPeer(env);
        auto const seq = env.seq(Account{"alice"});
        auto const first = payAt(env, seq, 40, 1);
        for (auto const& [peer, stx] :
             {std::pair{hub, first},
              std::pair{hub, payAt(env, seq, 40, 2)},
              std::pair{second, payAt(env, seq, 30, 3)}})
        {
            peer->onMessage(txMessage(*stx));
            env.app().getJobQueue().rendezvous();
        }
        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        auto const batched = batchedTo(*other);
        BEAST_EXPECTS(batched.size() == 1, std::to_string(batched.size()));
        BEAST_EXPECT(batched == std::vector<std::string>{serialized(*first)});
    }

    void
    testValidatorSeqBoundSubmit()
    {
        testcase(
            "A validator admits a client submit for a taken sequence only above 25% over its fee");
        Env env{*this, batchConfig(true, {})};
        payments(env, 0);
        auto const peer = makeBatchPeer(env);
        auto const seq = env.seq(Account{"alice"});
        auto const first = payAt(env, seq, 40, 1);
        auto const raised = payAt(env, seq, 51, 4);
        auto const result = [&env](STTx const& stx) {
            return submit(env, stx)[jss::engine_result].asString();
        };

        BEAST_EXPECT(result(*first) == "terQUEUED");
        BEAST_EXPECT(result(*payAt(env, seq, 40, 2)) == "telCAN_NOT_QUEUE_FEE");
        BEAST_EXPECT(result(*payAt(env, seq, 30, 3)) == "telCAN_NOT_QUEUE_FEE");
        BEAST_EXPECT(result(*payAt(env, seq, 50, 6)) == "telCAN_NOT_QUEUE_FEE");
        BEAST_EXPECT(result(*raised) == "terQUEUED");
        BEAST_EXPECT(result(*payAt(env, seq, 56, 5)) == "telCAN_NOT_QUEUE_FEE");
        BEAST_EXPECT(
            env.app().getOverlay().seqRelay().recorded(
                Account{"alice"}.id(), SeqProxy::rawSequence(seq)) == raised->getTransactionID());

        env.app().getOverlay().txBatches().tick();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(
            batchedTo(*peer) ==
            std::vector<std::string>({serialized(*first), serialized(*raised)}));
    }

    void
    testValidatorSeqBoundCharges()
    {
        testcase("A validator charges a peer from its second refused transaction for a sequence");
        Env env{*this, batchConfig(true, {})};
        payments(env, 0);
        auto const hub = makeBatchPeer(env);
        auto const seq = env.seq(Account{"alice"});
        auto const useless = [&hub] {
            return std::ranges::count(hub->charges(), resource::kFeeUselessData);
        };
        for (auto const& [fee, amount] : {std::pair<std::uint64_t, std::int64_t>{40, 1}, {40, 2}})
        {
            hub->onMessage(txMessage(*payAt(env, seq, fee, amount)));
            env.app().getJobQueue().rendezvous();
        }
        BEAST_EXPECTS(useless() == 0, std::to_string(useless()));
        hub->onMessage(txMessage(*payAt(env, seq, 30, 3)));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECTS(useless() == 1, std::to_string(useless()));
    }

    void
    run() override
    {
        testDigest();
        testCertification();
        testClaim();
        testFetchList();
        testUncertifiedResend();
        testPositionTxs();
        testPositionTxLookup();
        testPositionCap();
        testPositionCapRecomputes();
        testUnheldCount();
        testSealLedgerFromAuthor();
        testNoFetchWhileChecking();
        testConfig();
        testSealing();
        testSealAfterConsensus();
        testAckOnReceive();
        testRejected();
        testFetchOnMiss();
        testCheckModeIgnoresAcks();
        testApplyModeTakesAcks();
        testAuthorTakesAcks();
        testNoFetchWhileCheckQueued();
        testFetchChunks();
        testServeFetch();
        testRejectedNotFetched();
        testFetchedEquivocation();
        testAuthorRelay();
        testHubRoute();
        testValidatorRelayedSkipsOpenLedger();
        testValidatorBatchSkipsOpenLedger();
        testValidatorClientSubmit();
        testValidatorFailHardSubmit();
        testResubmitAfterExpiry();
        testConcurrentResubmit();
        testIdenticalBuild();
        testUncertifiedNotPending();
        testLedgerSeqWindow();
        testServeFetchCap();
        testFeatureVersion();
        testCheckModeHubRoutes();
        testCheckSubmitRoutes();
        testCheckSubmitValidatorBatches();
        testValidatorRefusesUnfunded();
        testValidatorFreeValid();
        testBatchedNotAppliedAgain();
        testCheckModeHubSkipsBatchApply();
        testCheckModeHubCachesHeld();
        testValidatorSeqBoundRelayed();
        testValidatorSeqBoundSubmit();
        testValidatorSeqBoundCharges();
    }
};

BEAST_DEFINE_TESTSUITE(TxBatch, overlay, xrpl);

}  // namespace xrpl::test
