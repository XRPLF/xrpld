#include <xrpld/overlay/TxBatches.h>

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/ledger/TransactionMaster.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/misc/ValidatorKeys.h>
#include <xrpld/app/misc/ValidatorList.h>
#include <xrpld/core/Config.h>
#include <xrpld/core/TimeKeeper.h>
#include <xrpld/overlay/CheckWithoutApply.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/SeqRelayTracker.h>
#include <xrpld/overlay/TxBatchStore.h>
#include <xrpld/overlay/detail/MessageLimits.h>

#include <xrpl/basics/Buffer.h>
#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/random.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/tokens.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/tx/apply.h>
#include <xrpl/tx/applySteps.h>

#include <boost/asio/error.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xrpl {

namespace {

// A certified batch this node lacks is asked for again after this long, as TransactionAcquire
// retries.
constexpr std::chrono::milliseconds kFetchRetry{250};

// The most digests one TMGetTxBatches may ask for.
constexpr int kMaxGetDigests = 64;
static_assert(
    std::cmp_equal(kMaxGetDigests, MessageLimitsBase::kMaxGetTxBatchDigests),
    "MessageLimits must drop a TMGetTxBatches that onGetBatches would refuse");

// The most transaction bytes one TMGetTxBatches reply serves.
constexpr std::size_t kMaxReplyBytes = megabytes(4);

// A reply is charged kFeeModerateBurdenPeer once per this many bytes served after the first.
constexpr std::size_t kReplyChargeBytes = megabytes(1);

constexpr std::size_t kSignatureMin = 64;
constexpr std::size_t kSignatureMax = 72;

// Sequences start from the microsecond clock, so a restarted author never reuses one.
std::uint64_t
firstSequence()
{
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(system_clock::now().time_since_epoch()).count());
}

bool
digestSized(std::string const& d)
{
    return d.size() == uint256::size();
}

bool
signatureSized(std::string const& sig)
{
    return sig.size() >= kSignatureMin && sig.size() <= kSignatureMax;
}

protocol::TMTxBatch
toWire(TxBatch const& batch, bool fetched)
{
    protocol::TMTxBatch m;
    m.set_authorkey(batch.author.data(), batch.author.size());
    m.set_sequence(batch.seq);
    m.set_ledgerseq(batch.ledgerSeq);
    for (auto const& tx : batch.txs)
    {
        Serializer s;
        tx->add(s);
        m.add_transactions(s.data(), s.size());
    }
    m.set_signature(batch.signature.data(), batch.signature.size());
    if (fetched)
        m.set_fetched(true);
    return m;
}

}  // namespace

TxBatches::TxBatches(Application& app, Overlay& overlay)
    : app_(app)
    , overlay_(overlay)
    , j_(app.getJournal("TxBatches"))
    , enabled_(app.config().txBatchEnable)
    , sealTxs_(app.config().txBatchSealTxs)
    , store_(
          app.config().txBatchCertifyAcks != 0 ? app.config().txBatchCertifyAcks : 2,
          app.config().txBatchMaxPositionTxs)
    , nextSeq_(firstSequence())
{
    if (enabled_)
    {
        ValidatorKeys const keys(app.config(), j_);
        if (keys.keys)
        {
            keys_.emplace(
                Keys{
                    .master = keys.keys->masterPublicKey,
                    .signing = keys.keys->publicKey,
                    .secret = keys.keys->secretKey});
        }
    }
}

TxBatches::~TxBatches() = default;

void
TxBatches::start()
{
    if (!enabled_ || app_.config().standalone())
        return;
    arm();
}

void
TxBatches::stop()
{
    std::scoped_lock const lock(timerMutex_);
    stopped_ = true;
    if (timer_)
        timer_->cancel();
}

bool
TxBatches::relayOnly() const
{
    return app_.config().txRelayMode == TxRelayMode::Check && !authoring();
}

void
TxBatches::arm()
{
    std::scoped_lock const lock(timerMutex_);
    if (stopped_)
        return;
    if (!timer_)
        timer_.emplace(app_.getIOContext());
    timer_->expires_after(app_.config().txBatchSealInterval);
    timer_->async_wait([weak = weak_from_this()](boost::system::error_code const& ec) {
        if (ec == boost::asio::error::operation_aborted)
            return;
        auto const self = weak.lock();
        if (!self)
            return;
        self->app_.getJobQueue().addJob(JtBatch, "TxBatchTick", [weak] {
            if (auto const s = weak.lock())
            {
                s->tick();
                s->arm();
            }
        });
    });
}

resource::Charge
TxBatches::onBatch(std::shared_ptr<Peer> const& peer, std::shared_ptr<protocol::TMTxBatch> const& m)
{
    if (std::cmp_greater(m->transactions_size(), kTxBatchMaxTxs))
    {
        count(Stat::Rejected);
        return resource::kFeeInvalidData;
    }
    if (m->transactions_size() == 0 || !publicKeyType(makeSlice(m->authorkey())) ||
        !signatureSized(m->signature()))
    {
        count(Stat::Rejected);
        return resource::kFeeMalformedRequest;
    }

    PublicKey const author{makeSlice(m->authorkey())};
    auto const master = app_.getValidators().getTrustedKey(author);
    if (!master)
        return resource::kFeeUselessData;

    // Transaction IDs from the raw bytes, so the digest needs no deserializing.
    auto ids = std::make_shared<std::vector<uint256>>();
    ids->reserve(m->transactions_size());
    for (auto const& raw : m->transactions())
        ids->push_back(sha512Half(HashPrefix::TransactionId, makeSlice(raw)));
    auto const digest = txBatchDigest(author, m->sequence(), m->ledgerseq(), *ids);

    // The signature is checked before the digest is suppressed, so a forged copy cannot shadow
    // the real batch.
    if (!verifyDigest(author, digest, makeSlice(m->signature()), false))
    {
        count(Stat::Rejected);
        return resource::kFeeInvalidSignature;
    }
    if (!app_.getHashRouter().addSuppressionPeer(digest, peer->id()))
        return m->fetched() ? resource::kFeeTrivialPeer : resource::kFeeUselessData;
    // Rejects a batch sealed outside [validated + 1, open + 1]; a requested reply is not charged.
    if (auto const sealed = m->ledgerseq();
        sealed <= app_.getLedgerMaster().getValidLedgerIndex() ||
        sealed > app_.getOpenLedger().current()->seq() + 1)
    {
        count(Stat::Rejected);
        bool const requested = m->fetched() && store_.requested(digest);
        store_.reject(digest, TxBatchStore::Clock::now());
        return requested ? resource::kFeeTrivialPeer : resource::kFeeUselessData;
    }
    if (store_.claim(*master, m->sequence(), digest) == TxBatchStore::Claim::Equivocation)
    {
        count(Stat::Rejected);
        JLOG(j_.warn()) << "Equivocating batch " << m->sequence() << " from "
                        << toBase58(TokenType::NodePublic, *master);
        // A reply to this node's request relays what it asked for; any other copy came from its
        // author.
        bool const requested = m->fetched() && store_.requested(digest);
        store_.reject(digest, TxBatchStore::Clock::now());
        return requested ? resource::kFeeTrivialPeer : resource::kFeeInvalidSignature;
    }
    // Batches are not relayed, so one that is not a fetch reply came from its author.
    if (!m->fetched())
    {
        std::scoped_lock const lock(authorsMutex_);
        authorPeers_[*master] = peer->id();
    }
    // The author's signature shows it holds the batch and covers its sealing ledger.
    if (store_.arrived(digest, *master, peer->id(), TxBatchStore::Clock::now(), m->ledgerseq()))
        count(Stat::Certified);

    app_.getJobQueue().addJob(
        JtTransaction,
        "RcvTxBatch",
        [weak = weak_from_this(),
         from = std::weak_ptr<Peer>(peer),
         m,
         ids,
         digest,
         author = *master,
         fromId = peer->id()] {
            if (auto const self = weak.lock())
                self->receive(from, m, ids, digest, author, fromId);
        });
    return resource::kFeeTrivialPeer;
}

bool
TxBatches::checkWith(
    std::shared_ptr<STTx const> const& tx,
    Rules const& sigRules,
    Rules const& rules,
    LedgerIndex validSeq,
    bool& excluded)
{
    auto& router = app_.getHashRouter();
    auto const [validity, reason] = checkValidity(router, *tx, sigRules);
    if (validity == Validity::SigBad)
    {
        JLOG(j_.debug()) << "Batched transaction " << tx->getTransactionID()
                         << " bad signature: " << reason;
        return false;
    }
    excluded = validity != Validity::Valid ||
        any(router.getFlags(tx->getTransactionID()) & HashRouterFlags::BAD) ||
        (tx->isFieldPresent(sfLastLedgerSequence) &&
         tx->getFieldU32(sfLastLedgerSequence) < validSeq) ||
        !isTesSuccess(preflight(app_, rules, *tx, TapNone, j_).ter);
    return true;
}

void
TxBatches::receive(
    std::weak_ptr<Peer> const& from,
    std::shared_ptr<protocol::TMTxBatch> const& m,
    std::shared_ptr<std::vector<uint256> const> const& txIds,
    uint256 const& digest,
    PublicKey const& author,
    Peer::ID fromId)
{
    auto reject = [this, &from, &digest](resource::Charge const& fee, std::string_view why) {
        count(Stat::Rejected);
        store_.reject(digest, TxBatchStore::Clock::now());
        JLOG(j_.debug()) << "Rejected batch: " << why;
        if (auto const peer = from.lock())
            peer->charge(fee, std::string{"tx batch "}.append(why));
    };

    auto batch = std::make_shared<TxBatch>(PublicKey{makeSlice(m->authorkey())});
    batch->digest = digest;
    batch->seq = m->sequence();
    batch->ledgerSeq = m->ledgerseq();
    batch->signature = Buffer{m->signature().data(), m->signature().size()};
    batch->txs.reserve(m->transactions_size());

    auto& ledgerMaster = app_.getLedgerMaster();
    auto const sigRules = ledgerMaster.getValidatedRules();
    auto const rules = app_.getOpenLedger().current()->rules();
    auto const validSeq = ledgerMaster.getValidLedgerIndex();
    for (int i = 0; i < m->transactions_size(); ++i)
    {
        std::shared_ptr<STTx const> tx;
        try
        {
            SerialIter sit(makeSlice(m->transactions(i)));
            tx = std::make_shared<STTx const>(sit);
        }
        catch (std::exception const& e)
        {
            reject(resource::kFeeInvalidData, e.what());
            return;
        }
        if (tx->getTransactionID() != (*txIds)[i] || isPseudoTx(*tx) || tx->isFlag(tfInnerBatchTxn))
        {
            reject(resource::kFeeInvalidData, "transaction");
            return;
        }
        bool excluded = false;
        if (!checkWith(tx, sigRules, rules, validSeq, excluded))
        {
            reject(resource::kFeeInvalidSignature, "signature");
            return;
        }
        if (excluded)
        {
            batch->excluded.insert(tx->getTransactionID());
            count(Stat::Excluded);
        }
        batch->txs.push_back(std::move(tx));
    }

    auto const now = TxBatchStore::Clock::now();
    auto const added = store_.add(batch, now);
    if (added == TxBatchStore::Added::Stale)
        store_.reject(digest, now);
    if (added != TxBatchStore::Added::New)
        return;
    count(Stat::Received);
    count(Stat::ReceivedTxs, batch->txs.size());
    if (m->fetched())
        count(Stat::Fetched);
    acknowledge(digest, batch->ledgerSeq);
    // A close may be waiting for this batch.
    app_.getOPs().batchHeld();

    auto& router = app_.getHashRouter();
    auto& master = app_.getMasterTransaction();
    auto& ops = app_.getOPs();
    // A validator or a mode=check node holds it unapplied; others apply it, which relays it.
    bool const checkOnly = relayOnly();
    bool const hold = validatorPath() || checkOnly;
    bool const legacy = hold && hasLegacyPeers();
    for (std::size_t i = 0; i < batch->txs.size(); ++i)
    {
        auto const& tx = batch->txs[i];
        auto const& id = tx->getTransactionID();
        if (batch->excluded.contains(id))
            continue;
        // Marked processed, so a later TMTransaction copy is dropped as a duplicate.
        HashRouterFlags flags = HashRouterFlags::UNDEFINED;
        router.shouldProcess(id, fromId, flags, kTxProcessInterval);
        router.setFlags(id, HashRouterFlags::BATCHED);
        if (hold)
        {
            if (legacy)
                relayToLegacy(*tx, makeSlice(m->transactions(static_cast<int>(i))));
            // A mode=check node caches it so acquiring a consensus set finds its leaf.
            if (checkOnly)
            {
                std::string reason;
                auto transaction = std::make_shared<Transaction>(tx, reason, app_);
                if (transaction->getStatus() != TransStatus::INVALID)
                    master.canonicalize(&transaction);
            }
            continue;
        }
        // A transaction this node already processed, from a client or a peer, is not redone.
        if (master.fetchFromCache(id))
            continue;
        std::string reason;
        auto transaction = std::make_shared<Transaction>(tx, reason, app_);
        if (transaction->getStatus() == TransStatus::INVALID)
            continue;
        ops.processTransaction(transaction, false, false, NetworkOPs::FailHard::No);
    }
    JLOG(j_.trace()) << "Held batch " << digest << " from "
                     << toBase58(TokenType::NodePublic, author) << " with " << batch->txs.size();
}

void
TxBatches::acknowledge(uint256 const& digest, LedgerIndex ledgerSeq)
{
    if (!keys_)
        return;
    auto const& k = *keys_;
    auto const sig = signDigest(k.signing, k.secret, txBatchAckDigest(digest, ledgerSeq));
    protocol::TMBatchAck ack;
    ack.set_digest(digest.data(), digest.size());
    ack.set_validatorkey(k.signing.data(), k.signing.size());
    ack.set_signature(sig.data(), sig.size());
    ack.set_ledgerseq(ledgerSeq);
    sendToFeaturePeers(std::make_shared<Message>(ack, protocol::mtBATCH_ACK));
    count(Stat::AcksSent);
    if (store_.addAck(digest, k.master, std::nullopt, TxBatchStore::Clock::now(), ledgerSeq))
        count(Stat::Certified);
}

resource::Charge
TxBatches::onAck(std::shared_ptr<Peer> const& peer, protocol::TMBatchAck const& m)
{
    // A check-mode non-author never positions from batches, so certification is unused there.
    if (relayOnly())
        return resource::kFeeTrivialPeer;
    if (!digestSized(m.digest()) || !publicKeyType(makeSlice(m.validatorkey())) ||
        !signatureSized(m.signature()))
        return resource::kFeeMalformedRequest;

    PublicKey const key{makeSlice(m.validatorkey())};
    auto const master = app_.getValidators().getTrustedKey(key);
    if (!master)
        return resource::kFeeUselessData;
    auto const digest = uint256::fromRaw(m.digest());
    if (!verifyDigest(
            key, txBatchAckDigest(digest, m.ledgerseq()), makeSlice(m.signature()), false))
        return resource::kFeeInvalidSignature;

    count(Stat::AcksReceived);
    auto const now = TxBatchStore::Clock::now();
    if (store_.addAck(digest, *master, peer->id(), now, m.ledgerseq()))
    {
        count(Stat::Certified);
        // The peer that sent the certifying acknowledgement holds the batch.
        if (store_.ask(digest, now, kFetchRetry))
        {
            protocol::TMGetTxBatches req;
            req.add_digests(digest.data(), digest.size());
            peer->send(std::make_shared<Message>(req, protocol::mtGET_TX_BATCHES));
            count(Stat::Asked);
        }
    }
    return resource::kFeeTrivialPeer;
}

resource::Charge
TxBatches::onGetBatches(std::shared_ptr<Peer> const& peer, protocol::TMGetTxBatches const& m)
{
    if (m.digests_size() > kMaxGetDigests ||
        !std::all_of(m.digests().begin(), m.digests().end(), digestSized))
        return resource::kFeeMalformedRequest;

    std::vector<uint256> digests;
    digests.reserve(m.digests_size());
    for (auto const& d : m.digests())
        digests.push_back(uint256::fromRaw(d));
    // Each digest is served once per request.
    std::ranges::sort(digests);
    auto const [last, end] = std::ranges::unique(digests);
    digests.erase(last, end);
    app_.getJobQueue().addJob(
        JtRequestedTxn,
        "TxBatchReply",
        [weak = weak_from_this(), to = std::weak_ptr<Peer>(peer), digests = std::move(digests)] {
            auto const self = weak.lock();
            auto const peer = to.lock();
            if (!self || !peer)
                return;
            std::size_t served = 0;
            for (auto const& d : digests)
            {
                auto const batch = self->store_.get(d);
                if (!batch)
                    continue;
                auto wire = toWire(*batch, true);
                std::size_t bytes = 0;
                for (auto const& raw : wire.transactions())
                    bytes += raw.size();
                // A batch past kMaxReplyBytes ends the reply, unless it is the reply's first.
                if (served != 0 && served + bytes > kMaxReplyBytes)
                    break;
                served += bytes;
                peer->send(std::make_shared<Message>(wire, protocol::mtTX_BATCH));
            }
            for (auto charged = kReplyChargeBytes; charged < served; charged += kReplyChargeBytes)
                peer->charge(resource::kFeeModerateBurdenPeer, "tx batch reply bytes");
        });
    return resource::kFeeModerateBurdenPeer;
}

void
TxBatches::relayToLegacy(STTx const& tx, Slice raw)
{
    auto const toSkip = app_.getHashRouter().shouldRelay(tx.getTransactionID());
    if (!toSkip)
        return;
    using namespace std::chrono;
    protocol::TMTransaction msg;
    msg.set_rawtransaction(raw.data(), raw.size());
    msg.set_status(protocol::tsCURRENT);
    msg.set_receivetimestamp(app_.getTimeKeeper().now().time_since_epoch().count());
    msg.set_firstseen(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    // The overlay sends a batched transaction only to peers without the feature.
    overlay_.relay(tx.getTransactionID(), msg, *toSkip);
}

TxBatches::Accepted
TxBatches::acceptRelayed(std::shared_ptr<STTx const> const& tx, Peer::ID from)
{
    auto const checked = checkWithoutApply(app_, *tx, j_);
    if (!checked)
        return {.charge = resource::kFeeUselessData};
    switch (overlay_.seqRelay().admit(
        tx->getAccountID(sfAccount), tx->getSeqProxy(), tx->getTransactionID(), *checked, from))
    {
        case SeqRelayTracker::Verdict::Refuse:
            return {};
        case SeqRelayTracker::Verdict::Charge:
            return {.charge = resource::kFeeUselessData};
        case SeqRelayTracker::Verdict::Pass:
            break;
    }
    bool const queued = admit(tx);
    if (hasLegacyPeers())
    {
        Serializer s;
        tx->add(s);
        relayToLegacy(*tx, s.slice());
    }
    return {.queued = queued, .charge = std::nullopt};
}

TER
TxBatches::checkSubmit(std::shared_ptr<STTx const> const& tx)
{
    auto const checked = checkWithoutApply(app_, *tx, j_);
    if (!checked)
        return checked.error();
    if (overlay_.seqRelay().admit(
            tx->getAccountID(sfAccount),
            tx->getSeqProxy(),
            tx->getTransactionID(),
            *checked,
            std::nullopt) != SeqRelayTracker::Verdict::Pass)
        return telCAN_NOT_QUEUE_FEE;
    return terQUEUED;
}

bool
TxBatches::admit(std::shared_ptr<STTx const> const& tx)
{
    if (!validatorPath())
        return false;
    auto const& id = tx->getTransactionID();
    // One batch per transaction on this node while a held batch carries it unresolved; once its
    // batch expires outside a ledger, a resubmit is batched again.
    bool const flagged = !app_.getHashRouter().setFlags(id, HashRouterFlags::BATCHED);
    bool full = false;
    {
        std::scoped_lock const lock(sealMutex_);
        if (queued_.contains(id) || (flagged && store_.pending(id)))
            return false;
        queued_.insert(id);
        pending_.push_back(tx);
        full = pending_.size() >= sealTxs_;
    }
    if (full)
    {
        app_.getJobQueue().addJob(JtBatch, "TxBatchSeal", [weak = weak_from_this()] {
            if (auto const self = weak.lock())
                self->seal();
        });
    }
    return true;
}

void
TxBatches::consensusReached(LedgerIndex seq)
{
    sealFloor_.store(seq + 1, std::memory_order_relaxed);
}

void
TxBatches::seal()
{
    std::vector<std::shared_ptr<STTx const>> txs;
    {
        std::scoped_lock const lock(sealMutex_);
        txs.swap(pending_);
    }
    if (txs.empty() || !keys_)
        return;

    auto const& k = *keys_;
    auto batch = std::make_shared<TxBatch>(k.signing);
    std::vector<uint256> ids;
    ids.reserve(txs.size());
    for (auto const& tx : txs)
        ids.push_back(tx->getTransactionID());
    batch->seq = nextSeq_.fetch_add(1, std::memory_order_relaxed);
    batch->ledgerSeq =
        std::max(app_.getOpenLedger().current()->seq(), sealFloor_.load(std::memory_order_relaxed));
    batch->digest = txBatchDigest(batch->author, batch->seq, batch->ledgerSeq, ids);
    batch->signature = signDigest(k.signing, k.secret, batch->digest);
    batch->txs = std::move(txs);

    auto const now = TxBatchStore::Clock::now();
    store_.claim(k.master, batch->seq, batch->digest);
    store_.add(batch, now);
    if (store_.addAck(batch->digest, k.master, std::nullopt, now, batch->ledgerSeq))
        count(Stat::Certified);
    // IDs leave queued_ after the store holds the acknowledged batch, so admit sees one of the two.
    {
        std::scoped_lock const lock(sealMutex_);
        for (auto const& id : ids)
            queued_.erase(id);
    }
    sendToFeaturePeers(std::make_shared<Message>(toWire(*batch, false), protocol::mtTX_BATCH));

    auto const n = batch->txs.size();
    count(Stat::Sealed);
    count(Stat::SealedTxs, n);
    auto& max = stats_[static_cast<std::size_t>(Stat::SealedMax)];
    auto seen = max.load(std::memory_order_relaxed);
    while (seen < n && !max.compare_exchange_weak(seen, n, std::memory_order_relaxed))
    {
    }
}

void
TxBatches::fetch()
{
    std::map<Peer::ID, std::vector<protocol::TMGetTxBatches>> requests;
    std::map<Peer::ID, std::shared_ptr<Peer>> peers;
    for (auto const& [digest, sources] : store_.toFetch(TxBatchStore::Clock::now(), kFetchRetry))
    {
        // Start from a random source so retries spread over the acknowledgers.
        auto const start = sources.size() > 1 ? randInt(sources.size() - 1) : std::size_t{0};
        for (std::size_t i = 0; i < sources.size(); ++i)
        {
            auto const id = sources[(start + i) % sources.size()];
            auto peer = overlay_.findPeerByShortID(id);
            if (!peer)
                continue;
            auto& chunks = requests[id];
            if (chunks.empty() || chunks.back().digests_size() >= kMaxGetDigests)
                chunks.emplace_back();
            chunks.back().add_digests(digest.data(), digest.size());
            peers.emplace(id, std::move(peer));
            count(Stat::Asked);
            break;
        }
    }
    for (auto const& [id, chunks] : requests)
    {
        for (auto const& req : chunks)
            peers[id]->send(std::make_shared<Message>(req, protocol::mtGET_TX_BATCHES));
    }
}

void
TxBatches::updateCertifyAcks()
{
    if (app_.config().txBatchCertifyAcks != 0)
        return;
    auto& validators = app_.getValidators();
    auto const n = validators.getTrustedMasterKeys().size();
    auto const q = validators.quorum();
    // n - q + 1 acknowledgements include one honest holder under the quorum's fault bound.
    store_.setCertifyAcks(n > 0 && q > 0 && q <= n ? n - q + 1 : 2);
}

void
TxBatches::tick()
{
    updateCertifyAcks();
    if (keys_)
    {
        auto const& signing = keys_->signing;
        seal();
        // An uncertified batch of ours goes out again, marked so a copy is not charged.
        for (auto const& b : store_.uncertified(signing, TxBatchStore::Clock::now(), kFetchRetry))
        {
            sendToFeaturePeers(std::make_shared<Message>(toWire(*b, true), protocol::mtTX_BATCH));
            count(Stat::Resent);
        }
    }
    fetch();
}

void
TxBatches::sendToFeaturePeers(std::shared_ptr<Message> const& m) const
{
    for (auto const& p : overlay_.getActivePeers())
    {
        if (p->supportsFeature(ProtocolFeature::TxBatch))
            p->send(m);
    }
}

std::vector<std::shared_ptr<Peer>>
TxBatches::route(STTx const& tx, std::vector<std::shared_ptr<Peer>> const& featurePeers) const
{
    if (authoring() ||
        any(app_.getHashRouter().getFlags(tx.getTransactionID()) & HashRouterFlags::BATCHED))
        return {};

    std::vector<std::pair<PublicKey, std::shared_ptr<Peer>>> authors;
    {
        std::scoped_lock const lock(authorsMutex_);
        for (auto const& [master, id] : authorPeers_)
        {
            auto const it = std::ranges::find_if(
                featurePeers, [id = id](auto const& p) { return p->id() == id; });
            if (it != featurePeers.end())
                authors.emplace_back(master, *it);
        }
    }
    if (authors.empty())
        return featurePeers;

    // One author per account, so an account's transactions share a batch stream.
    std::ranges::sort(authors, [](auto const& a, auto const& b) { return a.first < b.first; });
    auto const account = tx.getAccountID(sfAccount);
    std::uint64_t h = 0;
    std::memcpy(&h, account.data(), sizeof(h));
    return {authors[h % authors.size()].second};
}

std::string
TxBatches::takeStats()
{
    static constexpr std::array<std::string_view, static_cast<std::size_t>(Stat::Size)> kKeys{
        "sealed",
        "sealed_txs",
        "size_max",
        "received",
        "received_txs",
        "acks_sent",
        "acks_recv",
        "certified",
        "asked",
        "fetched",
        "rejected",
        "excluded",
        "resent"};
    std::string out;
    for (std::size_t i = 0; i < stats_.size(); ++i)
    {
        if (!out.empty())
            out += ' ';
        out.append(kKeys[i]).append(1, '=').append(
            std::to_string(stats_[i].exchange(0, std::memory_order_relaxed)));
    }
    out.append(" held=").append(std::to_string(store_.heldCount()));
    out.append(" certify_acks=").append(std::to_string(store_.certifyAcks()));
    return out;
}

}  // namespace xrpl
