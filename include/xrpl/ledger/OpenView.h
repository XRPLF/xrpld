#pragma once

#include <xrpl/basics/ShardedCowMap.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/detail/RawStateTable.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/XRPAmount.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace xrpl {

class Ledger;

/**
 * Wall-clock time the network first saw a transaction.
 */
using TxSeenTime = std::chrono::system_clock::time_point;

/**
 * `seen` in milliseconds since the Unix epoch, as peers relay it.
 */
inline std::uint64_t
txSeenMs(TxSeenTime seen)
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(seen.time_since_epoch()).count());
}

/**
 * The first-seen time a peer relayed in milliseconds since the Unix epoch, capped at the latest
 * time TxSeenTime holds.
 */
inline TxSeenTime
txSeenFromMs(std::uint64_t ms)
{
    constexpr auto kMaxMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(TxSeenTime::duration::max()).count();
    auto const bounded = std::min(ms, static_cast<std::uint64_t>(kMaxMs));
    return TxSeenTime{std::chrono::duration_cast<TxSeenTime::duration>(
        std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(bounded)})};
}

/**
 * The first-seen time to record for a transaction that arrived from a peer.
 *
 * @param arrived when the transaction arrived here
 * @param relayed the first-seen time the peer relayed with it, if any
 * @param maxBack how far before `arrived` a relayed time may reach
 * @return `relayed` bounded to [`arrived` - `maxBack`, `arrived`], or `arrived` without one
 */
TxSeenTime
firstSeenFromRelay(
    TxSeenTime arrived,
    std::optional<TxSeenTime> relayed,
    std::chrono::milliseconds maxBack);

/**
 * Open ledger construction tag.
 *
 * Views constructed with this tag will have the
 * rules of open ledgers applied during transaction
 * processing.
 */
inline constexpr struct OpenLedgerT
{
    explicit constexpr OpenLedgerT() = default;
} kOpenLedger{};

/**
 * Batch view construction tag.
 *
 * Views constructed with this tag are part of a stack of views
 * used during batch transaction application.
 */
inline constexpr struct BatchViewT
{
    explicit constexpr BatchViewT() = default;
} kBatchView{};

//------------------------------------------------------------------------------

/**
 * Writable ledger view that accumulates state and tx changes.
 *
 * @note Presented as ReadView to clients.
 */
class OpenView final : public ReadView, public TxsRawView
{
private:
    class TxsIterImpl;

    struct TxData
    {
        std::shared_ptr<Serializer const> txn;
        std::shared_ptr<Serializer const> meta;
        // When the network first saw the transaction
        TxSeenTime seen;

        // Constructor needed for emplacement in the map
        TxData(
            std::shared_ptr<Serializer const> const& txn,
            std::shared_ptr<Serializer const> const& meta,
            TxSeenTime seen)
            : txn(txn), meta(meta), seen(seen)
        {
        }
    };

    // List of tx, key order. Copies share unchanged shards.
    using TxsMap = ShardedCowMap<key_type, TxData>;

    TxsMap txs_;
    Rules rules_;
    LedgerHeader header_;
    ReadView const* base_;
    detail::RawStateTable items_;
    std::shared_ptr<void const> hold_;

    /**
     * In batch mode, the number of transactions already executed.
     */
    std::size_t baseTxCount_ = 0;

    /**
     * Open ledger only: the number of inner transactions of inserted batches.
     */
    std::size_t innerTxCount_ = 0;

    bool open_ = true;

public:
    OpenView() = delete;
    OpenView&
    operator=(OpenView&&) = delete;
    OpenView&
    operator=(OpenView const&) = delete;

    OpenView(OpenView&&) = default;

    /**
     * Construct a shallow copy.
     *
     * Effects:
     *
     *     Creates a new object with a copy of
     *     the modification state table.
     *
     * The objects managed by shared pointers are
     * not duplicated but shared between instances.
     * Since the SLEs are immutable, calls on the
     * RawView interface cannot break invariants.
     */
    OpenView(OpenView const&);

    /**
     * Construct an open ledger view.
     *
     * Effects:
     *
     *     The sequence number is set to the
     *     sequence number of parent plus one.
     *
     *     The parentCloseTime is set to the
     *     closeTime of parent.
     *
     *     If `hold` is not nullptr, retains
     *     ownership of a copy of `hold` until
     *     the MetaView is destroyed.
     *
     *     Calls to rules() will return the
     *     rules provided on construction.
     *
     * The tx list starts empty and will contain
     * all newly inserted tx.
     */
    OpenView(
        OpenLedgerT,
        ReadView const* base,
        Rules rules,
        std::shared_ptr<void const> hold = nullptr);

    OpenView(OpenLedgerT, Rules const& rules, std::shared_ptr<ReadView const> const& base)
        : OpenView(kOpenLedger, &*base, rules, base)
    {
    }

    OpenView(BatchViewT, OpenView& base) : OpenView(std::addressof(base))
    {
        baseTxCount_ = base.txCount();
    }

    /**
     * Construct a new last closed ledger.
     *
     * Effects:
     *
     *     The LedgerHeader is copied from the base.
     *
     *     The rules are inherited from the base.
     *
     * The tx list starts empty and will contain
     * all newly inserted tx.
     */
    OpenView(ReadView const* base, std::shared_ptr<void const> hold = nullptr);

    /**
     * Returns true if this reflects an open ledger.
     */
    bool
    open() const override
    {
        return open_;
    }

    /**
     * Return the number of tx inserted since creation.
     *
     * This is used to set the "apply ordinal"
     * when calculating transaction metadata.
     */
    std::size_t
    txCount() const;

    /**
     * Add the number of inner transactions of an inserted batch.
     *
     * Has no effect unless this is an open ledger view.
     */
    void
    addInnerTxCount(std::size_t count);

    /**
     * Apply changes.
     * Use apply(OpenView) when applying to OpenView to carry on innerTxCount_
     */
    void
    apply(TxsRawView& to) const;

    /**
     * Apply changes, including the inner transaction count.
     */
    void
    apply(OpenView& to) const;

    /**
     * Apply changes to a ledger, as apply(TxsRawView&) does, writing each of
     * its maps on up to `workers` threads (see Ledger::rawApply).
     */
    void
    apply(Ledger& to, unsigned workers) const;

    /**
     * Called with a transaction's key, serialized form and first-seen time.
     */
    using TxVisitor = std::function<void(key_type const&, Slice, TxSeenTime)>;

    /**
     * Visit the transactions inserted into this view, in key order, without deserializing them.
     *
     * @param f called with each transaction
     */
    void
    visitTxs(TxVisitor const& f) const;

    /**
     * Visit the transactions inserted into this view and not into `other`, in key order,
     * without deserializing them.
     *
     * @param other the view whose transactions are left out
     * @param f called with each transaction
     */
    void
    visitTxsNotIn(OpenView const& other, TxVisitor const& f) const;

    /**
     * When the network first saw a transaction inserted into this view.
     *
     * Inserting a transaction records the time of the insert; keepTxSeen() records an
     * earlier one.
     *
     * @return the time, or nothing if the transaction was not inserted into this view
     */
    [[nodiscard]] std::optional<TxSeenTime>
    txSeen(key_type const& key) const;

    /**
     * Record `seen` as the first-seen time of a transaction inserted into this view if it is
     * earlier than the time recorded.
     *
     * Does nothing for a transaction not inserted into this view.
     */
    void
    keepTxSeen(key_type const& key, TxSeenTime seen);

    // ReadView

    LedgerHeader const&
    header() const override;

    Fees const&
    fees() const override;

    Rules const&
    rules() const override;

    bool
    exists(Keylet const& k) const override;

    std::optional<key_type>
    succ(key_type const& key, std::optional<key_type> const& last = std::nullopt) const override;

    SLE::const_pointer
    read(Keylet const& k) const override;

    std::unique_ptr<SlesType::IterBase>
    slesBegin() const override;

    std::unique_ptr<SlesType::IterBase>
    slesEnd() const override;

    std::unique_ptr<SlesType::IterBase>
    slesUpperBound(UInt256 const& key) const override;

    std::unique_ptr<TxsType::IterBase>
    txsBegin() const override;

    std::unique_ptr<TxsType::IterBase>
    txsEnd() const override;

    bool
    txExists(key_type const& key) const override;

    TxType
    txRead(key_type const& key) const override;

    // RawView

    void
    rawErase(SLE::Ref sle) override;

    void
    rawInsert(SLE::Ref sle) override;

    void
    rawReplace(SLE::Ref sle) override;

    void
    rawDestroyXRP(XRPAmount const& fee) override;

    // TxsRawView

    void
    rawTxInsert(
        key_type const& key,
        std::shared_ptr<Serializer const> const& txn,
        std::shared_ptr<Serializer const> const& metaData) override;
};

}  // namespace xrpl
