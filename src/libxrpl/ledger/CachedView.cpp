#include <xrpl/ledger/CachedView.h>

#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/TaggedCache.ipp>  // IWYU pragma: keep
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/STLedgerEntry.h>

#include <cstddef>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace xrpl::detail {

bool
CachedViewImpl::exists(Keylet const& k) const
{
    // Key presence only, as Ledger::exists answers; a key in map_ is one the base holds.
    {
        std::scoped_lock const lock(mutex_);
        if (map_.contains(k.key))
            return true;
    }
    return base_.exists(k);
}

SLE::const_pointer
CachedViewImpl::read(Keylet const& k) const
{
    static CountedObjects::Counter kHits{"CachedView::hit"};
    static CountedObjects::Counter kHitsExpired{"CachedView::hitExpired"};
    static CountedObjects::Counter kMisses{"CachedView::miss"};
    bool cacheHit = false;
    bool baseRead = false;

    auto const digest = [&] -> std::optional<UInt256> {
        {
            std::scoped_lock const lock(mutex_);
            auto const iter = map_.find(k.key);
            if (iter != map_.end())
            {
                cacheHit = true;
                return iter->second;
            }
        }
        return base_.digest(k.key);
    }();
    if (!digest)
        return nullptr;
    auto sle = cache_.fetch(*digest, [&] {
        baseRead = true;
        return base_.read(k);
    });
    // If the sle is null, then a failure must have occurred in base_.read()
    XRPL_ASSERT(sle || baseRead, "xrpl::CachedView::read : null SLE result from base");
    if (cacheHit && baseRead)
    {
        kHitsExpired.increment();
    }
    else if (cacheHit)
    {
        kHits.increment();
    }
    else
    {
        kMisses.increment();
    }

    if (!cacheHit)
    {
        // Avoid acquiring this lock unless necessary. It is only necessary if
        // the key was not found in the map_. The lock is needed to add the key
        // and digest.
        std::scoped_lock const lock(mutex_);
        map_.emplace(k.key, *digest);
    }
    if (!sle || !k.check(*sle))
        return nullptr;
    return sle;
}

void
CachedViewImpl::readBatch(std::span<key_type const> keys, std::span<SLE::const_pointer> out) const
{
    XRPL_ASSERT(keys.size() == out.size(), "xrpl::CachedView::readBatch : one output per key");
    // The keys present in the base, with their digests.
    std::vector<std::size_t> present;
    std::vector<UInt256> digests;
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        out[i] = nullptr;
        if (auto const digest = base_.digest(keys[i]))
        {
            present.push_back(i);
            digests.push_back(*digest);
        }
    }

    std::vector<SLE::const_pointer> sles(digests.size());
    cache_.fetchBatch(digests, sles, [&](std::size_t n) {
        return base_.read(keylet::unchecked(keys[present[n]]));
    });

    {
        std::scoped_lock const lock(mutex_);
        for (std::size_t n = 0; n < present.size(); ++n)
            map_.emplace(keys[present[n]], digests[n]);
    }
    for (std::size_t n = 0; n < present.size(); ++n)
        out[present[n]] = std::move(sles[n]);
}

}  // namespace xrpl::detail
