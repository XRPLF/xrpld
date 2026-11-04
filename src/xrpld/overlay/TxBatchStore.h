#pragma once

#include <xrpl/basics/Buffer.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STTx.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * Ledgers after its sealing ledger that a batch's unresolved transactions stay in positions.
 */
inline constexpr LedgerIndex kTxBatchHoldLedgers = 5;

/**
 * The digest a batch author signs: the author key, batch sequence, sealing ledger and the IDs of
 * the batch's transactions in order.
 */
uint256
txBatchDigest(
    PublicKey const& author,
    std::uint64_t seq,
    LedgerIndex ledgerSeq,
    std::span<uint256 const> txIds);

/**
 * The digest a validator signs to acknowledge that it holds the batch `batchDigest`, sealed in
 * ledger `ledgerSeq`.
 */
uint256
txBatchAckDigest(uint256 const& batchDigest, LedgerIndex ledgerSeq);

/**
 * Transactions one validator admitted, sealed and signed as one batch.
 */
struct TxBatch
{
    explicit TxBatch(PublicKey const& authorKey) : author(authorKey)
    {
    }

    uint256 digest;
    /**
     * The author's validator signing key.
     */
    PublicKey author;
    std::uint64_t seq = 0;
    /**
     * The author's open ledger sequence when it sealed the batch.
     */
    LedgerIndex ledgerSeq = 0;
    /**
     * Every transaction the digest covers, in order.
     */
    std::vector<std::shared_ptr<STTx const>> txs;
    /**
     * Transactions of `txs` that failed this node's preflight; left out of positions.
     */
    HashSet<uint256> excluded;
    Buffer signature;
};

/**
 * Batches this node holds or has seen acknowledged, their acknowledgements and certification,
 * and which of their transactions a ledger has resolved.
 *
 * A batch is certified once `certifyAcks` distinct validators acknowledged it, the author's own
 * acknowledgement included. Thread safe.
 */
class TxBatchStore
{
public:
    using PeerId = std::uint32_t;
    using Clock = std::chrono::steady_clock;

    enum class Claim : std::uint8_t {
        New,           ///< first digest seen for this author and sequence
        Same,          ///< the digest already claimed for this author and sequence
        Equivocation,  ///< a different digest was claimed for this author and sequence
    };

    enum class Added : std::uint8_t {
        New,        ///< stored
        Duplicate,  ///< already held
        Stale,      ///< sealed too long before the last built ledger to enter a position
    };

    /**
     * Batches of a position: those it takes and those left for later ledgers by the cap.
     */
    struct PositionBatches
    {
        std::size_t selected = 0;
        std::size_t skipped = 0;
    };

    /**
     * @param certifyAcks the acknowledgements that certify a batch
     * @param maxPositionTxs the most transactions a position takes from batches; 0 is unbounded
     */
    explicit TxBatchStore(std::size_t certifyAcks, std::size_t maxPositionTxs = 0);

    void
    setCertifyAcks(std::size_t certifyAcks);

    [[nodiscard]] std::size_t
    certifyAcks() const;

    /**
     * @return the most transactions a position takes from batches; 0 is unbounded
     */
    [[nodiscard]] std::size_t
    maxPositionTxs() const;

    /**
     * Record that `authorMaster` signed `digest` as its batch `seq`.
     */
    Claim
    claim(PublicKey const& authorMaster, std::uint64_t seq, uint256 const& digest);

    /**
     * Hold a batch whose author signature and transactions were checked.
     */
    Added
    add(std::shared_ptr<TxBatch const> batch, Clock::time_point now);

    /**
     * Record that `validator` (a master key) holds `digest`, sealed in ledger `sealedIn`, as told
     * by peer `from`. The first sealing ledger named stands until the author's signed batch
     * arrives.
     *
     * @return true when this acknowledgement certified the batch
     */
    bool
    addAck(
        uint256 const& digest,
        PublicKey const& validator,
        std::optional<PeerId> from,
        Clock::time_point now,
        LedgerIndex sealedIn);

    /**
     * Record that a copy of `digest`, signed by `author` (a master key) as sealed in `sealedIn`,
     * arrived from peer `from` and waits for its transactions' check: the signature counts as the
     * author's acknowledgement, and the batch is not asked for while the check runs.
     *
     * @return true when this certified the batch
     */
    bool
    arrived(
        uint256 const& digest,
        PublicKey const& author,
        PeerId from,
        Clock::time_point now,
        LedgerIndex sealedIn);

    [[nodiscard]] bool
    held(uint256 const& digest) const;

    [[nodiscard]] bool
    certified(uint256 const& digest) const;

    [[nodiscard]] std::shared_ptr<TxBatch const>
    get(uint256 const& digest) const;

    /**
     * Record that this node rejected the batch `digest`, so it is never asked for again.
     */
    void
    reject(uint256 const& digest, Clock::time_point now);

    /**
     * Certified batches this node does not hold, has not rejected, is not checking and has not
     * asked for within `retry`, each with the peers that told it of the batch; each returned batch
     * is marked asked at `now`.
     */
    std::vector<std::pair<uint256, std::vector<PeerId>>>
    toFetch(Clock::time_point now, Clock::duration retry);

    /**
     * Whether to ask for `digest` now: certified, not held, not rejected, not being checked and
     * not asked within `retry`; if so it is marked asked at `now`.
     */
    bool
    ask(uint256 const& digest, Clock::time_point now, Clock::duration retry);

    /**
     * @return true when this node asked a peer for `digest`, a batch it does not hold
     */
    [[nodiscard]] bool
    requested(uint256 const& digest) const;

    /**
     * Batches signed by `author` that this node holds and that are not certified, sent or last
     * returned more than `retry` before `now`; each is marked returned at `now`.
     */
    std::vector<std::shared_ptr<TxBatch const>>
    uncertified(PublicKey const& author, Clock::time_point now, Clock::duration retry);

    /**
     * Call `f` once for each unresolved transaction of the certified batches this node holds that
     * were sealed before ledger `closingSeq` opened. With a cap of N transactions, only the
     * batches of the position selection: whole batches in (`ledgerSeq`, digest) order up to the
     * first whose unresolved transactions would take the count past N, yielded in that order.
     */
    void
    forEachPositionTx(
        LedgerIndex closingSeq,
        std::function<void(std::shared_ptr<STTx const> const&)> const& f) const;

    /**
     * @return true when `forEachPositionTx(closingSeq, ...)` yields `txId`
     */
    [[nodiscard]] bool
    positionTx(uint256 const& txId, LedgerIndex closingSeq) const;

    /**
     * @return the batches with an unresolved transaction that the position of `closingSeq` takes,
     *         and those the cap leaves out
     */
    [[nodiscard]] PositionBatches
    positionBatches(LedgerIndex closingSeq) const;

    /**
     * @return the certified batches sealed before ledger `closingSeq` opened, recent enough to
     *         enter its position, that this node neither holds nor rejected
     */
    [[nodiscard]] std::size_t
    unheld(LedgerIndex closingSeq) const;

    /**
     * @return true when `txId` is in a certified batch this node holds and no ledger has
     *         resolved it
     */
    [[nodiscard]] bool
    pending(uint256 const& txId) const;

    /**
     * After building ledger `builtSeq`, drop `txIds` (applied or failed for good) from later
     * positions, and the batches sealed more than kTxBatchHoldLedgers before it.
     */
    void
    resolve(LedgerIndex builtSeq, std::span<uint256 const> txIds, Clock::time_point now);

    /**
     * @return the batches held
     */
    [[nodiscard]] std::size_t
    heldCount() const;

    /**
     * Add to `parsed` each transaction of `txIds` that `parsed` lacks and a batch this node holds
     * carries.
     */
    void
    findTxs(std::span<uint256 const> txIds, ParsedTxs& parsed) const;

private:
    struct Entry
    {
        std::shared_ptr<TxBatch const> batch;
        std::set<PublicKey> acks;
        std::vector<PeerId> sources;
        Clock::time_point created;
        std::optional<Clock::time_point> asked;
        // The sealing ledger the first acknowledgement named, then the author's signed batch.
        std::optional<LedgerIndex> sealedIn;
        bool certified = false;
        bool rejected = false;
        // A copy arrived and its check has not finished.
        bool checking = false;
    };

    // The batches a capped position takes for one closing ledger at one store generation.
    struct Selection
    {
        LedgerIndex closingSeq = 0;
        std::uint64_t generation = 0;
        // In (ledgerSeq, digest) order.
        std::vector<uint256> batches;
        HashSet<uint256> chosen;
        std::size_t skipped = 0;
    };

    bool
    certifiedLocked(Entry const& e) const;

    // A held certified batch sealed before `closingSeq` with a transaction still to propose.
    bool
    positionCandidateLocked(Entry const& e, LedgerIndex closingSeq) const;

    // The capped selection for `closingSeq`, recomputed only after the store changed.
    Selection const&
    selectionLocked(LedgerIndex closingSeq) const;

    bool
    addAckLocked(
        Entry& e,
        PublicKey const& validator,
        std::optional<PeerId> from,
        LedgerIndex sealedIn) const;

    mutable std::mutex mutex_;
    std::size_t certifyAcks_;
    std::size_t const maxPositionTxs_;
    HashMap<uint256, Entry> entries_;
    std::map<std::pair<PublicKey, std::uint64_t>, uint256> claims_;
    // Transactions a built ledger resolved, by the sequence of that ledger.
    HashMap<uint256, LedgerIndex> resolved_;
    // Digests of the held batches that carry each transaction.
    HashMap<uint256, std::vector<uint256>> txBatches_;
    LedgerIndex lastBuilt_ = 0;
    // Bumped when a batch is added, certified or dropped, or a transaction resolved.
    std::uint64_t generation_ = 0;
    mutable std::optional<Selection> selection_;
};

}  // namespace xrpl
