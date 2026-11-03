#pragma once

#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/TxBatchStore.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/resource/Charge.h>

#include <boost/asio/steady_timer.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace protocol {
class TMTxBatch;
class TMBatchAck;
class TMGetTxBatches;
}  // namespace protocol

namespace xrpl {

class Application;
class Message;
class Overlay;
class Rules;

/**
 * Transaction batches with availability acknowledgements, a peer feature (`txbatch`).
 *
 * A validator seals the transactions it admitted into a signed batch every seal interval or at
 * the seal size and sends it to every peer that negotiated the feature. A receiver checks each
 * transaction once, holds the batch, and a validator receiver sends a signed acknowledgement to
 * the same peers, naming the batch's sealing ledger. A batch acknowledged by `certifyAcks`
 * validators is certified; a node told of a certified batch it lacks, with no copy of it being
 * checked, asks a peer that acknowledged it. A node that is not a validator sends each client
 * transaction to one batch author instead of every peer.
 */
class TxBatches : public std::enable_shared_from_this<TxBatches>
{
public:
    TxBatches(Application& app, Overlay& overlay);
    ~TxBatches();

    TxBatches(TxBatches const&) = delete;
    TxBatches&
    operator=(TxBatches const&) = delete;

    /**
     * Arm the seal timer; a standalone server never arms it.
     */
    void
    start();

    void
    stop();

    /**
     * @return true when [tx_batch] enables the feature
     */
    [[nodiscard]] bool
    enabled() const
    {
        return enabled_;
    }

    /**
     * @return true when enabled and this node holds validator keys, so it seals batches
     */
    [[nodiscard]] bool
    authoring() const
    {
        return enabled_ && keys_.has_value();
    }

    /**
     * A batch from `peer`; the I/O thread checks its size, author and signature and queues its
     * transactions for checking.
     *
     * @return the charge for `peer`
     */
    resource::Charge
    onBatch(std::shared_ptr<Peer> const& peer, std::shared_ptr<protocol::TMTxBatch> const& m);

    /**
     * An acknowledgement from `peer`; ignored unchecked when relayOnly(), whose open ledger holds
     * no batched transaction for a position or a close wait to take.
     *
     * @return the charge for `peer`
     */
    resource::Charge
    onAck(std::shared_ptr<Peer> const& peer, protocol::TMBatchAck const& m);

    /**
     * A request from `peer` for held batches.
     *
     * @return the charge for `peer`
     */
    resource::Charge
    onGetBatches(std::shared_ptr<Peer> const& peer, protocol::TMGetTxBatches const& m);

    /**
     * @return true when at least one connected peer negotiated transaction batches
     */
    [[nodiscard]] bool
    active() const
    {
        return enabled_ && featurePeers_.load(std::memory_order_relaxed) != 0;
    }

    /**
     * The overlay's counts of active peers: those that negotiated transaction batches, and all.
     */
    void
    setPeerCounts(std::size_t featurePeers, std::size_t activePeers)
    {
        featurePeers_.store(featurePeers, std::memory_order_relaxed);
        activePeers_.store(activePeers, std::memory_order_relaxed);
    }

    /**
     * @return true when this validator seals batches for peers that take them, so it checks
     *         client submits and relayed transactions once and batches them without its open
     *         ledger; a fail-hard submit is applied to its open ledger, then batched
     */
    [[nodiscard]] bool
    validatorPath() const
    {
        return authoring() && active();
    }

    /**
     * @return true when [tx_relay] mode=check and this node seals no batches, so it checks and
     *         relays or holds a transaction from a peer, a batch or a fetched consensus set
     *         without applying it to its open ledger
     */
    [[nodiscard]] bool
    relayOnly() const;

    /**
     * Queue a transaction this node admitted for its next batch. Does nothing off the validator
     * path, when the transaction is already queued, or when a held batch carries it unresolved.
     *
     * @return true when the transaction was queued
     */
    bool
    admit(std::shared_ptr<STTx const> const& tx);

    /**
     * What acceptRelayed did with a relayed transaction.
     */
    struct Accepted
    {
        // Queued for this node's next batch
        bool queued = false;
        // The charge for the sending peer when the transaction is dropped and charged
        std::optional<resource::Charge> charge;
    };

    /**
     * A transaction relayed by peer `from` to a validator on the validator path, its signature
     * already checked: checked once by checkWithoutApply and the overlay's SeqRelayTracker, queued
     * for this node's next batch and relayed one by one to peers without the feature.
     *
     * @return whether it was queued, and the charge for `from` when it is dropped and charged
     */
    Accepted
    acceptRelayed(std::shared_ptr<STTx const> const& tx, Peer::ID from);

    /**
     * The check a validator on the validator path runs for a client submit: checkWithoutApply,
     * then the overlay's SeqRelayTracker.
     *
     * @return terQUEUED when the transaction may be batched, telCAN_NOT_QUEUE_FEE when another
     *         transaction holds its sequence at too close a fee level, else the result that
     *         refuses it
     */
    TER
    checkSubmit(std::shared_ptr<STTx const> const& tx);

    /**
     * Seal the queued transactions, then ask for certified batches this node lacks.
     */
    void
    tick();

    /**
     * Consensus agreed on ledger `seq`. Batches sealed from now on name at least `seq + 1`, so
     * the ledger after `seq` takes only batches sealed before this agreement, certified while
     * `seq` is built.
     */
    void
    consensusReached(LedgerIndex seq);

    /**
     * The peers among `featurePeers` that get a per-transaction relay of `tx`: none for a batch
     * author or a transaction already in a batch; otherwise the one author peer chosen by the
     * transaction's account, or every feature peer while no author is known.
     */
    std::vector<std::shared_ptr<Peer>>
    route(STTx const& tx, std::vector<std::shared_ptr<Peer>> const& featurePeers) const;

    TxBatchStore&
    store()
    {
        return store_;
    }

    /**
     * Reads and resets the counters behind the Perf `txbatches` line.
     *
     * @return `key=value` pairs separated by spaces
     */
    std::string
    takeStats();

private:
    enum class Stat : std::uint8_t {
        Sealed,
        SealedTxs,
        SealedMax,
        Received,
        ReceivedTxs,
        AcksSent,
        AcksReceived,
        Certified,
        Asked,
        Fetched,
        Rejected,
        Excluded,
        Resent,
        Size
    };

    void
    count(Stat s, std::uint64_t n = 1) noexcept
    {
        stats_[static_cast<std::size_t>(s)].fetch_add(n, std::memory_order_relaxed);
    }

    // Checks, holds and acknowledges a batch whose signature passed, then hands its new
    // transactions on.
    void
    receive(
        std::weak_ptr<Peer> const& from,
        std::shared_ptr<protocol::TMTxBatch> const& m,
        std::shared_ptr<std::vector<uint256> const> const& txIds,
        uint256 const& digest,
        PublicKey const& author,
        Peer::ID fromId);

    void
    acknowledge(uint256 const& digest, LedgerIndex ledgerSeq);

    void
    seal();

    void
    fetch();

    void
    updateCertifyAcks();

    void
    sendToFeaturePeers(std::shared_ptr<Message> const& m) const;

    // Relays `tx` one by one to the peers without the feature, once per HashRouter relay window.
    void
    relayToLegacy(STTx const& tx, Slice raw);

    [[nodiscard]] bool
    hasLegacyPeers() const
    {
        return activePeers_.load(std::memory_order_relaxed) >
            featurePeers_.load(std::memory_order_relaxed);
    }

    bool
    checkWith(
        std::shared_ptr<STTx const> const& tx,
        Rules const& sigRules,
        Rules const& rules,
        LedgerIndex validSeq,
        bool& excluded);

    void
    arm();

    Application& app_;
    Overlay& overlay_;
    beast::Journal j_;
    bool const enabled_;
    // This node's validator keys, when it has them.
    struct Keys
    {
        PublicKey master;
        PublicKey signing;
        SecretKey secret;
    };
    std::optional<Keys> keys_;
    std::size_t const sealTxs_;
    TxBatchStore store_;

    std::mutex sealMutex_;
    std::vector<std::shared_ptr<STTx const>> pending_;
    // IDs of the transactions in pending_ and in a batch being sealed.
    HashSet<uint256> queued_;
    std::atomic<std::uint64_t> nextSeq_;
    // The lowest ledger a batch sealed now names
    std::atomic<LedgerIndex> sealFloor_{0};
    std::atomic<std::size_t> featurePeers_{0};
    std::atomic<std::size_t> activePeers_{0};

    mutable std::mutex authorsMutex_;
    // The peer each batch author's batches arrive from, by the author's master key.
    HashMap<PublicKey, Peer::ID> authorPeers_;

    std::mutex timerMutex_;
    std::optional<boost::asio::steady_timer> timer_;
    bool stopped_ = false;

    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Stat::Size)> stats_{};
};

}  // namespace xrpl
