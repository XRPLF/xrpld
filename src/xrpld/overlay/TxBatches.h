#pragma once

#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/TxBatchStore.h>

#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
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
 * the same peers. A batch acknowledged by `certifyAcks` validators is certified; a node told of a
 * certified batch it lacks asks a peer that acknowledged it. A node that is not a validator sends
 * each client transaction to one batch author instead of every peer.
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
     * An acknowledgement from `peer`.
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
     * Queue a transaction this node admitted for its next batch. Does nothing unless authoring or
     * when the transaction is already in a batch.
     */
    void
    admit(std::shared_ptr<STTx const> const& tx);

    /**
     * The checks a batch receiver runs once per transaction: signature (cached in HashRouter) and
     * preflight.
     *
     * @return false when the signature is bad; `excluded` is set when the transaction passes the
     *         signature check and fails preflight
     */
    bool
    check(std::shared_ptr<STTx const> const& tx, bool& excluded);

    /**
     * Seal the queued transactions, then ask for certified batches this node lacks.
     */
    void
    tick();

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
    acknowledge(uint256 const& digest);

    void
    seal();

    void
    fetch();

    void
    updateCertifyAcks();

    void
    sendToFeaturePeers(std::shared_ptr<Message> const& m) const;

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
    std::atomic<std::uint64_t> nextSeq_;

    mutable std::mutex authorsMutex_;
    // The peer each batch author's batches arrive from, by the author's master key.
    HashMap<PublicKey, Peer::ID> authorPeers_;

    std::mutex timerMutex_;
    std::optional<boost::asio::steady_timer> timer_;
    bool stopped_ = false;

    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Stat::Size)> stats_{};
};

}  // namespace xrpl
