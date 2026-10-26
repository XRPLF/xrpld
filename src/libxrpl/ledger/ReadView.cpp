#include <xrpl/ledger/ReadView.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/detail/ReadViewFwdRange.h>
#include <xrpl/ledger/entries/AmendmentsEntry.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <unordered_set>

namespace xrpl {

ReadView::SlesType::SlesType(ReadView const& view) : ReadViewFwdRange(view)
{
}

auto
ReadView::SlesType::begin() const -> Iterator
{
    return Iterator(view_, view_->slesBegin());
}

auto
ReadView::SlesType::end() const -> Iterator
{
    return Iterator(view_, view_->slesEnd());
}

auto
ReadView::SlesType::upperBound(key_type const& key) const -> Iterator
{
    return Iterator(view_, view_->slesUpperBound(key));
}

void
ReadView::readBatch(std::span<key_type const> keys, std::span<SLE::const_pointer> out) const
{
    XRPL_ASSERT(keys.size() == out.size(), "xrpl::ReadView::readBatch : one output per key");
    for (std::size_t i = 0; i < keys.size(); ++i)
        out[i] = read(keylet::unchecked(keys[i]));
}

void
ReadView::forEachTx(std::function<void(STTx const&)> const& f, ParsedTxs const*) const
{
    for (auto const& [tx, meta] : txs)
        f(*tx);
}

ReadView::TxsType::TxsType(ReadView const& view) : ReadViewFwdRange(view)
{
}

bool
ReadView::TxsType::empty() const
{
    return begin() == end();
}

auto
ReadView::TxsType::begin() const -> Iterator
{
    return Iterator(view_, view_->txsBegin());
}

auto
ReadView::TxsType::end() const -> Iterator
{
    return Iterator(view_, view_->txsEnd());
}

Rules
makeRulesGivenLedger(DigestAwareReadView const& ledger, Rules const& current)
{
    return makeRulesGivenLedger(ledger, current.presets());
}

Rules
makeRulesGivenLedger(
    DigestAwareReadView const& ledger,
    std::unordered_set<UInt256, beast::Uhash<>> const& presets)
{
    Keylet const k = keylet::amendments();
    std::optional const digest = ledger.digest(k.key);
    if (digest)
    {
        if (AmendmentsEntryR const entry(k, ledger); entry)
            return Rules(presets, digest, entry->getFieldV256(sfAmendments));
    }
    return Rules(presets);
}

}  // namespace xrpl
