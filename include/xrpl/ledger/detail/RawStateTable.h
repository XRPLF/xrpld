#pragma once

#include <xrpl/basics/Mutex.hpp>
#include <xrpl/basics/ShardedCowMap.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/XRPAmount.h>

#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace xrpl::detail {

// Helper class that buffers raw modifications
class RawStateTable
{
public:
    using key_type = ReadView::key_type;

    RawStateTable() = default;

    RawStateTable(RawStateTable const& rhs)
        : items_{rhs.items_}
        , erasedRuns_{std::make_unique<xrpl::Mutex<ErasedRuns>>(*rhs.erasedRuns_->lock())}
        , dropsDestroyed_{rhs.dropsDestroyed_} {};

    RawStateTable(RawStateTable&&) = default;

    RawStateTable&
    operator=(RawStateTable&&) = delete;
    RawStateTable&
    operator=(RawStateTable const&) = delete;

    void
    apply(RawView& to) const;

    /**
     * Appends this table's writes to `out`, in key order, as apply() makes them.
     */
    void
    writes(std::vector<RawEntryWrite>& out) const;

    /**
     * The XRP this table destroyed, as apply() hands it on.
     */
    [[nodiscard]] XRPAmount
    dropsDestroyed() const
    {
        return dropsDestroyed_;
    }

    [[nodiscard]] bool
    exists(ReadView const& base, Keylet const& k) const;

    [[nodiscard]] std::optional<key_type>
    succ(ReadView const& base, key_type const& key, std::optional<key_type> const& last) const;

    void
    erase(SLE::Ref sle);

    void
    insert(SLE::Ref sle);

    void
    replace(SLE::Ref sle);

    [[nodiscard]] SLE::const_pointer
    read(ReadView const& base, Keylet const& k) const;

    void
    destroyXRP(XRPAmount const& fee);

    [[nodiscard]] std::unique_ptr<ReadView::SlesType::IterBase>
    slesBegin(ReadView const& base) const;

    [[nodiscard]] std::unique_ptr<ReadView::SlesType::IterBase>
    slesEnd(ReadView const& base) const;

    [[nodiscard]] std::unique_ptr<ReadView::SlesType::IterBase>
    slesUpperBound(ReadView const& base, UInt256 const& key) const;

private:
    enum class Action {
        Erase,
        Insert,
        Replace,
    };

    class SlesIterImpl;

    struct SleAction
    {
        Action action;
        SLE::pointer sle;

        // Constructor needed for emplacement in the map
        SleAction(Action action, SLE::pointer sle) : action(action), sle(std::move(sle))
        {
        }
    };

    // Copies share unchanged shards, so copying a view costs one pointer.
    using ItemsT = ShardedCowMap<key_type, SleAction>;
    ItemsT items_;

    // Memo of contiguous runs of erased base keys, so succ() stays linear
    // instead of quadratic when transactions in one open ledger walk a
    // directory that earlier transactions deleted from (e.g. payments consuming
    // a deep order book). runs[a] = b means every key of `base` in (a, b] is
    // erased in items_. Facts depend only on the immutable base and on erasures,
    // so they stay valid until an erased key is re-inserted (insert() clears the
    // memo). Unlike ApplyStateTable, a published OpenView is read by several
    // threads at once and succ() writes the memo, so the map is wrapped in an
    // xrpl::Mutex that makes it unreachable without holding the lock. Held by
    // pointer so the table stays movable (xrpl::Mutex is not movable).
    using ErasedRuns = std::map<key_type, key_type>;
    std::unique_ptr<xrpl::Mutex<ErasedRuns>> erasedRuns_ =
        std::make_unique<xrpl::Mutex<ErasedRuns>>();

    XRPAmount dropsDestroyed_{0};
};

}  // namespace xrpl::detail
