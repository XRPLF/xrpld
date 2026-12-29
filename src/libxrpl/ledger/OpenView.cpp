#include <xrpl/ledger/OpenView.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/XRPAmount.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace xrpl {

TxSeenTime
firstSeenFromRelay(
    TxSeenTime arrived,
    std::optional<TxSeenTime> relayed,
    std::chrono::milliseconds maxBack)
{
    if (!relayed)
        return arrived;
    return std::clamp(*relayed, arrived - maxBack, arrived);
}

class OpenView::TxsIterImpl : public TxsType::IterBase
{
private:
    bool metadata_;
    TxsMap::ConstIterator iter_;

public:
    explicit TxsIterImpl(bool metadata, TxsMap::ConstIterator iter)
        : metadata_(metadata), iter_(iter)
    {
    }

    [[nodiscard]] std::unique_ptr<BaseType>
    copy() const override
    {
        return std::make_unique<TxsIterImpl>(metadata_, iter_);
    }

    [[nodiscard]] bool
    equal(BaseType const& impl) const override
    {
        if (auto const p = dynamic_cast<TxsIterImpl const*>(&impl))
            return iter_ == p->iter_;
        return false;
    }

    void
    increment() override
    {
        ++iter_;
    }

    [[nodiscard]] value_type
    dereference() const override
    {
        value_type result;
        {
            SerialIter sit(iter_->second.txn->slice());
            result.first = std::make_shared<STTx const>(sit);
        }
        if (metadata_)
        {
            SerialIter sit(iter_->second.meta->slice());
            result.second = std::make_shared<STObject const>(sit, sfMetadata);
        }
        return result;
    }
};

//------------------------------------------------------------------------------

OpenView::OpenView(OpenView const& rhs)
    : ReadView(rhs)
    , TxsRawView(rhs)
    , txs_{rhs.txs_}
    , rules_{rhs.rules_}
    , header_{rhs.header_}
    , base_{rhs.base_}
    , items_{rhs.items_}
    , hold_{rhs.hold_}
    , innerTxCount_{rhs.innerTxCount_}
    , open_{rhs.open_} {};

OpenView::OpenView(OpenLedgerT, ReadView const* base, Rules rules, std::shared_ptr<void const> hold)
    : rules_(std::move(rules)), header_(base->header()), base_(base), hold_(std::move(hold))
{
    header_.validated = false;
    header_.accepted = false;
    header_.seq = base_->header().seq + 1;
    header_.parentCloseTime = base_->header().closeTime;
    header_.parentHash = base_->header().hash;
}

OpenView::OpenView(ReadView const* base, std::shared_ptr<void const> hold)
    : rules_(base->rules())
    , header_(base->header())
    , base_(base)
    , hold_(std::move(hold))
    , open_(base->open())
{
}

std::size_t
OpenView::txCount() const
{
    return baseTxCount_ + txs_.size() + innerTxCount_;
}

void
OpenView::addInnerTxCount(std::size_t count)
{
    if (open())
        innerTxCount_ += count;
}

void
OpenView::apply(TxsRawView& to) const
{
    items_.apply(to);
    for (auto const& item : txs_)
        to.rawTxInsert(item.first, item.second.txn, item.second.meta);
}

void
OpenView::apply(OpenView& to) const
{
    apply(static_cast<TxsRawView&>(to));
    to.addInnerTxCount(innerTxCount_);
}

void
OpenView::apply(Ledger& to, unsigned workers) const
{
    to.rawDestroyXRP(items_.dropsDestroyed());
    std::vector<RawEntryWrite> entries;
    items_.writes(entries);
    std::vector<RawTxWrite> txs;
    txs.reserve(txs_.size());
    for (auto const& [key, data] : txs_)
        txs.push_back({.key = &key, .txn = data.txn.get(), .meta = data.meta.get()});
    to.rawApply(entries, txs, workers);
}

void
OpenView::visitTxs(TxVisitor const& f) const
{
    for (auto const& [key, data] : txs_)
        f(key, data.txn->slice(), data.seen);
}

void
OpenView::visitTxsNotIn(OpenView const& other, TxVisitor const& f) const
{
    // Both maps are in key order, so one merge walk finds the keys only this view holds.
    auto theirs = other.txs_.begin();
    for (auto const& [key, data] : txs_)
    {
        while (theirs != other.txs_.end() && theirs->first < key)
            ++theirs;
        if (theirs != other.txs_.end() && theirs->first == key)
            continue;
        f(key, data.txn->slice(), data.seen);
    }
}

std::optional<TxSeenTime>
OpenView::txSeen(key_type const& key) const
{
    auto const it = txs_.find(key);
    if (it == txs_.end())
        return std::nullopt;
    return it->second.seen;
}

void
OpenView::keepTxSeen(key_type const& key, TxSeenTime seen)
{
    auto const it = txs_.find(key);
    if (it == txs_.end() || it->second.seen <= seen)
        return;
    // The key is present, so this only makes its shard writable and returns it.
    auto const result = txs_.tryEmplace(key, nullptr, nullptr, seen);
    XRPL_ASSERT(!result.second, "xrpl::OpenView::keepTxSeen : transaction present");
    result.first->second.seen = seen;
}

//---

LedgerHeader const&
OpenView::header() const
{
    return header_;
}

Fees const&
OpenView::fees() const
{
    return base_->fees();
}

Rules const&
OpenView::rules() const
{
    return rules_;
}

bool
OpenView::exists(Keylet const& k) const
{
    return items_.exists(*base_, k);
}

auto
OpenView::succ(key_type const& key, std::optional<key_type> const& last) const
    -> std::optional<key_type>
{
    return items_.succ(*base_, key, last);
}

SLE::const_pointer
OpenView::read(Keylet const& k) const
{
    return items_.read(*base_, k);
}

auto
OpenView::slesBegin() const -> std::unique_ptr<SlesType::IterBase>
{
    return items_.slesBegin(*base_);
}

auto
OpenView::slesEnd() const -> std::unique_ptr<SlesType::IterBase>
{
    return items_.slesEnd(*base_);
}

auto
OpenView::slesUpperBound(UInt256 const& key) const -> std::unique_ptr<SlesType::IterBase>
{
    return items_.slesUpperBound(*base_, key);
}

auto
OpenView::txsBegin() const -> std::unique_ptr<TxsType::IterBase>
{
    return std::make_unique<TxsIterImpl>(!open(), txs_.cbegin());
}

auto
OpenView::txsEnd() const -> std::unique_ptr<TxsType::IterBase>
{
    return std::make_unique<TxsIterImpl>(!open(), txs_.cend());
}

bool
OpenView::txExists(key_type const& key) const
{
    return txs_.contains(key);
}

auto
OpenView::txRead(key_type const& key) const -> TxType
{
    auto const iter = txs_.find(key);
    if (iter == txs_.end())
        return base_->txRead(key);
    auto const& item = iter->second;
    auto stx = std::make_shared<STTx const>(SerialIter{item.txn->slice()});
    decltype(TxType::second) sto;
    if (item.meta)
    {
        sto = std::make_shared<STObject const>(SerialIter{item.meta->slice()}, sfMetadata);
    }
    else
    {
        sto = nullptr;
    }
    return {std::move(stx), std::move(sto)};
}

//---

void
OpenView::rawErase(SLE::Ref sle)
{
    items_.erase(sle);
}

void
OpenView::rawInsert(SLE::Ref sle)
{
    items_.insert(sle);
}

void
OpenView::rawReplace(SLE::Ref sle)
{
    items_.replace(sle);
}

void
OpenView::rawDestroyXRP(XRPAmount const& fee)
{
    items_.destroyXRP(fee);
    // VFALCO Deduct from header_.totalDrops ?
    //        What about child views?
}

//---

void
OpenView::rawTxInsert(
    key_type const& key,
    std::shared_ptr<Serializer const> const& txn,
    std::shared_ptr<Serializer const> const& metaData)
{
    auto const result = txs_.tryEmplace(key, txn, metaData, std::chrono::system_clock::now());
    if (!result.second)
        Throw<std::logic_error>(std::format("rawTxInsert: duplicate TX id: {}", to_string(key)));
}

}  // namespace xrpl
