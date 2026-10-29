#include <xrpld/overlay/SeqRelayTracker.h>

#include <xrpld/app/misc/TxQ.h>
#include <xrpld/overlay/CheckWithoutApply.h>
#include <xrpld/overlay/Peer.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SeqProxy.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <vector>

namespace xrpl {

SeqRelayTracker::SeqRelayTracker(std::uint32_t retryPercent, std::size_t maxEntries)
    : retryPercent_(retryPercent), maxEntries_(std::max<std::size_t>(maxEntries, 1))
{
}

SeqRelayTracker::Verdict
SeqRelayTracker::admit(
    AccountID const& account,
    SeqProxy seq,
    uint256 const& id,
    CheckedTx const& checked,
    std::optional<Peer::ID> from)
{
    std::scoped_lock const lock(mutex_);
    dropPassed(account, checked.accountSeq);
    Key const key{.account = account, .seq = seq};
    if (auto const found = index_.find(key); found != index_.end())
    {
        auto const it = found->second;
        if (it->id == id)
            return Verdict::Pass;
        if (checked.feeLevel > increaseFeeLevel(it->feeLevel, retryPercent_))
        {
            // The replacement is recorded now, so it moves to the back of the recording order.
            it->id = id;
            it->feeLevel = checked.feeLevel;
            it->ledgerSeq = ledger_;
            it->refused.clear();
            lru_.splice(lru_.end(), lru_, it);
            return Verdict::Pass;
        }
        if (!from)
            return Verdict::Refuse;
        if (std::ranges::find(it->refused, *from) != it->refused.end() ||
            it->refused.size() >= kMaxRefusedPeers)
            return Verdict::Charge;
        it->refused.push_back(*from);
        return Verdict::Refuse;
    }

    if (lru_.size() >= maxEntries_)
        erase(lru_.begin());
    lru_.push_back(
        Entry{
            .key = key,
            .id = id,
            .feeLevel = checked.feeLevel,
            .ledgerSeq = ledger_,
            .refused = {}});
    auto const it = std::prev(lru_.end());
    index_.emplace(key, it);
    accounts_[account].push_back(it);
    return Verdict::Pass;
}

void
SeqRelayTracker::onLedger(LedgerIndex seq)
{
    std::scoped_lock const lock(mutex_);
    ledger_ = std::max(ledger_, seq);
    while (!lru_.empty() && lru_.front().ledgerSeq + kMaxAge <= ledger_)
        erase(lru_.begin());
}

std::size_t
SeqRelayTracker::size() const
{
    std::scoped_lock const lock(mutex_);
    return lru_.size();
}

std::size_t
SeqRelayTracker::size(AccountID const& account) const
{
    std::scoped_lock const lock(mutex_);
    auto const mine = accounts_.find(account);
    return mine == accounts_.end() ? 0 : mine->second.size();
}

std::optional<uint256>
SeqRelayTracker::recorded(AccountID const& account, SeqProxy seq) const
{
    std::scoped_lock const lock(mutex_);
    auto const found = index_.find(Key{.account = account, .seq = seq});
    if (found == index_.end())
        return std::nullopt;
    return found->second->id;
}

void
SeqRelayTracker::erase(List::iterator it)
{
    index_.erase(it->key);
    if (auto const mine = accounts_.find(it->key.account); mine != accounts_.end())
    {
        std::erase(mine->second, it);
        if (mine->second.empty())
            accounts_.erase(mine);
    }
    lru_.erase(it);
}

void
SeqRelayTracker::dropPassed(AccountID const& account, std::uint32_t accountSeq)
{
    auto const mine = accounts_.find(account);
    if (mine == accounts_.end())
        return;
    std::vector<List::iterator> passed;
    for (auto const it : mine->second)
    {
        if (it->key.seq.isSeq() && it->key.seq.value() < accountSeq)
            passed.push_back(it);
    }
    for (auto const it : passed)
        erase(it);
}

}  // namespace xrpl
