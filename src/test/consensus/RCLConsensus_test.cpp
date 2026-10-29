#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>

#include <xrpld/app/consensus/RCLConsensus.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/overlay/TxBatchStore.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace xrpl::test {

class RCLConsensus_test : public beast::unit_test::Suite
{
    void
    testInitialPositionByAge()
    {
        testcase("the initial position holds only transactions first seen minAge before close");
        using namespace std::chrono_literals;
        jtx::Env env(*this);
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        jtx::Account const carol{"carol"};
        env.fund(jtx::XRP(10'000), alice, bob, carol);
        env.close();

        env(jtx::pay(alice, bob, jtx::XRP(1)));
        env(jtx::pay(bob, carol, jtx::XRP(1)));
        env(jtx::pay(carol, alice, jtx::XRP(1)));
        OpenView view(*env.current());
        std::vector<uint256> ids;
        view.visitTxs([&](uint256 const& key, Slice, TxSeenTime) { ids.push_back(key); });
        BEAST_EXPECT(ids.size() == 3);

        auto const close = std::chrono::system_clock::now();
        view.keepTxSeen(ids[0], close - 2s);
        auto const minAge = ConsensusParms{}.txMinAgeAtClose;

        auto const makeSet = [&] {
            auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
            set->setUnbacked();
            return set;
        };
        auto const keys = [](SHAMap const& set) {
            std::vector<uint256> out;
            set.visitLeaves([&](auto const& item) { out.push_back(item->key()); });
            return out;
        };

        auto set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close, minAge) == 2);
        BEAST_EXPECT(keys(*set) == std::vector<uint256>{ids[0]});
        // The item is the transaction's serialized form, as peers hash it.
        auto const item = set->peekItem(ids[0]);
        auto const [tx, meta] = view.txRead(ids[0]);
        Serializer s;
        tx->add(s);
        BEAST_EXPECT(item && item->slice() == s.slice());

        set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close + minAge + 1s, minAge) == 0);
        BEAST_EXPECT(keys(*set).size() == 3);

        set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close, 0ms) == 0);
        BEAST_EXPECT(keys(*set).size() == 3);
    }

    void
    testInitialPositionFromBatches()
    {
        testcase("the initial position holds certified batches sealed before the closing ledger");
        jtx::Env env(*this);
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        env.fund(jtx::XRP(10'000), alice, bob);
        env.close();

        auto const seq = env.seq(alice);
        env(jtx::pay(alice, bob, jtx::XRP(1)));
        env(jtx::pay(alice, bob, jtx::XRP(1)));
        env(jtx::pay(alice, bob, jtx::XRP(1)));
        OpenView const view(*env.current());
        std::vector<std::shared_ptr<STTx const>> open;
        view.visitTxs(
            [&](uint256 const& key, Slice, TxSeenTime) { open.push_back(view.txRead(key).first); });
        BEAST_EXPECT(open.size() == 3);
        // Sealed by a validator but not yet in this node's open ledger.
        auto const absent = env.jt(jtx::pay(alice, bob, jtx::XRP(1)), jtx::Seq(seq + 3)).stx;

        auto const closing = view.seq();
        auto const [authorPk, authorSk] = randomKeyPair(KeyType::Secp256k1);
        auto const [otherPk, otherSk] = randomKeyPair(KeyType::Secp256k1);
        auto const now = TxBatchStore::Clock::now();
        TxBatchStore store{2};
        std::uint64_t batchSeq = 0;
        auto const addBatch =
            [&](LedgerIndex sealedIn, std::vector<std::shared_ptr<STTx const>> txs, bool certify) {
                auto batch = std::make_shared<TxBatch>(authorPk);
                std::vector<uint256> ids;
                ids.reserve(txs.size());
                for (auto const& tx : txs)
                    ids.push_back(tx->getTransactionID());
                batch->seq = ++batchSeq;
                batch->ledgerSeq = sealedIn;
                batch->digest = txBatchDigest(authorPk, batch->seq, sealedIn, ids);
                batch->txs = std::move(txs);
                store.add(batch, now);
                store.addAck(batch->digest, authorPk, std::nullopt, now, sealedIn);
                if (certify)
                    store.addAck(batch->digest, otherPk, 1, now, sealedIn);
            };
        addBatch(closing - 1, {open[0], open[1], absent}, true);
        // Sealed while the closing ledger was open: a later position.
        addBatch(closing, {open[2]}, true);
        // Not certified.
        addBatch(closing - 1, {open[2]}, false);

        auto const makeSet = [&] {
            auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
            set->setUnbacked();
            return set;
        };
        auto const keys = [](SHAMap const& set) {
            std::vector<uint256> out;
            set.visitLeaves([&](auto const& item) { out.push_back(item->key()); });
            std::ranges::sort(out);
            return out;
        };
        auto const idsOf = [](std::vector<std::shared_ptr<STTx const>> const& txs) {
            std::vector<uint256> out;
            out.reserve(txs.size());
            for (auto const& tx : txs)
                out.push_back(tx->getTransactionID());
            std::ranges::sort(out);
            return out;
        };

        // Beside an open ledger, only batched transactions it holds.
        auto set = makeSet();
        BEAST_EXPECT(addBatchPositionTxs(&view, store, *set, closing) == 2);
        BEAST_EXPECT(keys(*set) == idsOf({open[0], open[1]}));
        auto const item = set->peekItem(open[0]->getTransactionID());
        Serializer s;
        open[0]->add(s);
        BEAST_EXPECT(item && item->slice() == s.slice());

        // Without one, every batched transaction.
        set = makeSet();
        BEAST_EXPECT(addBatchPositionTxs(nullptr, store, *set, closing) == 3);
        BEAST_EXPECT(keys(*set) == idsOf({open[0], open[1], absent}));

        // The next ledger's position takes the later batch too.
        set = makeSet();
        BEAST_EXPECT(addBatchPositionTxs(&view, store, *set, closing + 1) == 3);

        testcase("a disputed transaction is adopted when the initial position would take it");
        auto const all = std::vector{open[0], open[1], open[2], absent};
        for (auto const at : {closing, closing + 1})
        {
            for (OpenView const* v : {&view, static_cast<OpenView const*>(nullptr)})
            {
                set = makeSet();
                addBatchPositionTxs(v, store, *set, at);
                for (auto const& tx : all)
                {
                    auto const& id = tx->getTransactionID();
                    BEAST_EXPECT(isBatchPositionTx(v, store, id, at) == set->hasItem(id));
                }
            }
        }
        BEAST_EXPECT(isBatchPositionTx(nullptr, store, absent->getTransactionID(), closing));
        BEAST_EXPECT(!isBatchPositionTx(&view, store, absent->getTransactionID(), closing));
        BEAST_EXPECT(!isBatchPositionTx(nullptr, store, open[2]->getTransactionID(), closing));
        BEAST_EXPECT(isBatchPositionTx(nullptr, store, open[2]->getTransactionID(), closing + 1));
        // Resolved by a built ledger.
        std::vector<uint256> const applied{open[0]->getTransactionID()};
        store.resolve(closing, applied, TxBatchStore::Clock::now());
        BEAST_EXPECT(!isBatchPositionTx(nullptr, store, open[0]->getTransactionID(), closing + 1));
    }

    void
    testConsensusTxsFromBatches()
    {
        testcase("the accepted set takes the transactions batches hold instead of parsing them");
        jtx::Env env(*this);
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        env.fund(jtx::XRP(10'000), alice, bob);
        env.close();

        auto const seq = env.seq(alice);
        std::vector<std::shared_ptr<STTx const>> txs;
        txs.reserve(4);
        for (std::uint32_t i = 0; i < 4; ++i)
            txs.push_back(env.jt(jtx::pay(alice, bob, jtx::XRP(1)), jtx::Seq(seq + i)).stx);

        // A batch this node holds carries the first two; it need not be certified.
        auto const [authorPk, authorSk] = randomKeyPair(KeyType::Secp256k1);
        TxBatchStore store{2};
        auto batch = std::make_shared<TxBatch>(authorPk);
        batch->seq = 1;
        batch->ledgerSeq = env.current()->seq();
        batch->txs = {txs[0], txs[1]};
        batch->digest = txBatchDigest(
            authorPk,
            batch->seq,
            batch->ledgerSeq,
            std::vector<uint256>{txs[0]->getTransactionID(), txs[1]->getTransactionID()});
        BEAST_EXPECT(store.add(batch, TxBatchStore::Clock::now()) == TxBatchStore::Added::New);

        // The consensus set: all four, and an item that does not parse.
        auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
        set->setUnbacked();
        std::vector<uint256> ids;
        for (auto const& tx : txs)
        {
            Serializer s;
            tx->add(s);
            set->addItem(
                SHAMapNodeType::TnTransactionNm, makeShamapitem(tx->getTransactionID(), s.slice()));
            ids.push_back(tx->getTransactionID());
        }
        uint256 const junk{7};
        Serializer bad;
        for (int i = 0; i < 8; ++i)
            bad.add32(0xFFFF'FFFF);
        set->addItem(SHAMapNodeType::TnTransactionNm, makeShamapitem(junk, bad.slice()));
        ids.push_back(junk);

        ParsedTxs parsed;
        store.findTxs(ids, parsed);
        BEAST_EXPECT(parsed.size() == 2);
        BEAST_EXPECT(parsed.at(txs[0]->getTransactionID()) == txs[0]);
        BEAST_EXPECT(parsed.at(txs[1]->getTransactionID()) == txs[1]);

        CanonicalTXSet canonical{set->getHash().asUInt256()};
        std::set<TxID> failed;
        BEAST_EXPECT(addConsensusTxs(*set, parsed, canonical, failed, env.journal) == 5);
        BEAST_EXPECT(failed == std::set<TxID>{junk});
        BEAST_EXPECT(canonical.size() == 4);
        BEAST_EXPECT(parsed.size() == 4);
        for (auto const& [key, tx] : canonical)
        {
            auto const& id = tx->getTransactionID();
            BEAST_EXPECT(parsed.at(id) == tx);
            // The batch's own objects, not copies parsed from the set.
            bool const batched =
                id == txs[0]->getTransactionID() || id == txs[1]->getTransactionID();
            BEAST_EXPECT((std::ranges::find(txs, tx) != txs.end()) == batched);
            BEAST_EXPECT(std::ranges::find(ids, id) != ids.end());
        }
    }

public:
    void
    testInitialPositionMinAge()
    {
        testcase("only fast_rounds on a networked server holds young transactions back");
        using namespace std::chrono_literals;
        ConsensusParms const off{};
        ConsensusParms on{};
        on.fastRounds = true;
        BEAST_EXPECT(initialPositionMinAge(off, false) == 0ms);
        BEAST_EXPECT(initialPositionMinAge(off, true) == 0ms);
        BEAST_EXPECT(initialPositionMinAge(on, false) == on.txMinAgeAtClose);
        BEAST_EXPECT(initialPositionMinAge(on, true) == 0ms);
    }

    void
    run() override
    {
        testInitialPositionByAge();
        testInitialPositionMinAge();
        testInitialPositionFromBatches();
        testConsensusTxsFromBatches();
    }
};

BEAST_DEFINE_TESTSUITE(RCLConsensus, consensus, xrpl);

}  // namespace xrpl::test
