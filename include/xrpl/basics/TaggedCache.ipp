#pragma once

#include <xrpl/basics/IntrusivePointer.ipp>
#include <xrpl/basics/Log.h>  // IWYU pragma: keep
#include <xrpl/basics/TaggedCache.h>
#include <xrpl/basics/scope.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

namespace xrpl {

namespace detail {

// Replace-policy tags selecting how TaggedCache::canonicalizeImpl resolves a
// collision when the key already exists:
//   - ReplaceCached: always replace the cached value with `data`. `data` is
//     never written back and may be const.
//   - ReplaceClient: keep the cached value and write it back into `data` (the
//     client's pointer), which must therefore be writable.
//   - ReplaceDynamically: call the supplied callback to decide per call; `data`
//     is written back when the cached value is kept, so it must be writable.
struct ReplaceCached
{
};

struct ReplaceClient
{
};

struct ReplaceDynamically
{
};

}  // namespace detail

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline TaggedCache<
    Key,
    T,
    IsKeyCache,
    SharedWeakUnionPointer,
    SharedPointerType,
    Hash,
    KeyEqual,
    Mutex>::
    TaggedCache(
        std::string const& name,
        int size,
        ClockType::duration expiration,
        ClockType& clock,
        beast::Journal journal,
        beast::insight::Collector::Ptr const& collector)
    : journal_(journal)
    , clock_(clock)
    , stats_(
          name,
          [this] { collectMetrics(); },
          collector)
    , name_(name)
    , targetSize_(size)
    , targetAge_(expiration)
{
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline auto
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    clock() -> ClockType&
{
    return clock_;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline std::size_t
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    size() const
{
    std::scoped_lock const lock(mutex_);
    return cache_.size();
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline int
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getCacheSize() const
{
    std::scoped_lock const lock(mutex_);
    return cacheCount_;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline int
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getTrackSize() const
{
    std::scoped_lock const lock(mutex_);
    return cache_.size();
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline float
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getHitRate()
{
    std::scoped_lock const lock(mutex_);
    auto const total = static_cast<float>(hits_ + misses_);
    return hits_ * (100.0f / std::max(1.0f, total));
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    clear()
{
    std::scoped_lock const lock(mutex_);
    cache_.clear();
    cacheCount_ = 0;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    reset()
{
    std::scoped_lock const lock(mutex_);
    cache_.clear();
    cacheCount_ = 0;
    hits_ = 0;
    misses_ = 0;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class KeyComparable>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    touchIfExists(KeyComparable const& key)
{
    std::scoped_lock const lock(mutex_);
    auto const iter(cache_.find(key));
    if (iter == cache_.end())
    {
        ++stats_.misses;
        return false;
    }
    iter->second.touch(clock_.now());
    ++stats_.hits;
    return true;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    sweep()
{
    ScanGuard const scan(scans_);
    ClockType::time_point const now(clock_.now());
    ClockType::time_point whenExpire;

    {
        std::scoped_lock const lock(mutex_);

        if (targetSize_ == 0 || (static_cast<int>(cache_.size()) <= targetSize_))
        {
            whenExpire = now - targetAge_;
        }
        else
        {
            whenExpire = now - (targetAge_ * targetSize_ / cache_.size());

            ClockType::duration const minimumAge(std::chrono::seconds(1));
            if (whenExpire > (now - minimumAge))
                whenExpire = now - minimumAge;

            JLOG(journal_.trace())
                << name_ << " is growing fast " << cache_.size() << " of " << targetSize_
                << " aging at " << (now - whenExpire).count() << " of " << targetAge_.count();
        }
    }

    std::chrono::steady_clock::duration lockHeld{};
    std::size_t chunks = 0;
    std::vector<key_type> expired;

    for (auto& partition : cache_.map())
    {
        std::size_t bucket = 0;
        std::size_t bucketCount = 0;
        do
        {
            // Declared before the lock so the swept pointers are released after it.
            SweptPointersVector swept;
            std::scoped_lock const lock(mutex_);
            auto const start = std::chrono::steady_clock::now();

            // Re-read each chunk so a rehash resumes at the same index on the new count.
            bucketCount = partition.bucket_count();
            auto const last = std::min(bucket + kSweepChunkBuckets, bucketCount);
            expired.clear();
            cacheCount_ -= sweepBuckets(partition, bucket, last, whenExpire, now, swept, expired);
            for (auto const& key : expired)
                partition.erase(key);
            bucket = std::max(bucket, last);

            lockHeld += std::chrono::steady_clock::now() - start;
            ++chunks;
        } while (bucket < bucketCount);
    }

    JLOG(journal_.debug())
        << name_ << " TaggedCache sweep lock duration "
        << std::chrono::duration_cast<std::chrono::milliseconds>(lockHeld).count() << "ms over "
        << chunks << " chunks";
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline int
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    sweepBuckets(
        CacheType::MapType& partition,
        std::size_t first,
        std::size_t last,
        ClockType::time_point const& whenExpire,
        [[maybe_unused]] ClockType::time_point const& now,
        [[maybe_unused]] SweptPointersVector& swept,
        std::vector<key_type>& expired)
{
    if constexpr (IsKeyCache)
    {
        for (std::size_t bucket = first; bucket < last; ++bucket)
        {
            for (auto it = partition.begin(bucket); it != partition.end(bucket); ++it)
            {
                auto& entry = it->second;
                if (entry.lastAccess > now)
                {
                    entry.lastAccess = now;
                }
                else if (entry.lastAccess <= whenExpire)
                {
                    expired.push_back(it->first);
                }
            }
        }
        return 0;
    }
    else
    {
        int cacheRemovals = 0;
        for (std::size_t bucket = first; bucket < last; ++bucket)
        {
            for (auto it = partition.begin(bucket); it != partition.end(bucket); ++it)
            {
                auto& entry = it->second;
                if (entry.isWeak())
                {
                    if (entry.isExpired())
                    {
                        swept.push_back(std::move(entry.ptr));
                        expired.push_back(it->first);
                    }
                }
                else if (entry.lastAccess <= whenExpire)
                {
                    ++cacheRemovals;
                    if (entry.ptr.useCount() == 1)
                    {
                        swept.push_back(std::move(entry.ptr));
                        expired.push_back(it->first);
                    }
                    else
                    {
                        entry.ptr.convertToWeak();
                    }
                }
            }
        }
        return cacheRemovals;
    }
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    del(key_type const& key, bool valid)
{
    // Remove from cache, if !valid, remove from map too. Returns true if removed from cache
    std::scoped_lock const lock(mutex_);

    auto const cit = cache_.find(key);

    if (cit == cache_.end())
        return false;

    Entry& entry = cit->second;

    bool ret = false;

    if (entry.isCached())
    {
        --cacheCount_;
        entry.ptr.convertToWeak();
        ret = true;
    }

    if (!valid || entry.isExpired())
        cache_.erase(cit);

    return ret;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Policy, class Callback>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeImpl(
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        Policy policy,
        Callback&& replaceCallback)
{
    std::scoped_lock<MutexType> const lock(mutex_);
    return canonicalizeImpl(lock, key, data, policy, std::forward<Callback>(replaceCallback));
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Policy, class Callback>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeImpl(
        std::scoped_lock<MutexType> const&,
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        [[maybe_unused]] Policy policy,
        [[maybe_unused]] Callback&& replaceCallback)
{
    // Return canonical value, store if needed, refresh in cache
    // Return values: true=we had the data already

    // `Policy` is one of:
    //   - detail::ReplaceCached: always replace the cached value with `data`;
    //     `data` is never written back and may be const.
    //   - detail::ReplaceClient: keep the cached value and write it back into
    //     `data` (the client's pointer), which must therefore be writable.
    //   - detail::ReplaceDynamically: call `replaceCallback` to decide at run
    //     time; `data` must be writable.
    // For the latter two the write-back below requires a mutable `data`, so
    // passing a const argument is a compile error.
    constexpr bool replaceCached = std::is_same_v<Policy, detail::ReplaceCached>;

    auto const cit = cache_.find(key);

    if (cit == cache_.end())
    {
        cache_.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(key),
            std::forward_as_tuple(clock_.now(), data));
        ++cacheCount_;
        return false;
    }

    Entry& entry = cit->second;
    entry.touch(clock_.now());

    auto const shouldReplaceCached = [&] {
        if constexpr (replaceCached)
        {
            return true;
        }
        else if constexpr (std::is_same_v<Policy, detail::ReplaceClient>)
        {
            return false;
        }
        else
        {
            return replaceCallback(entry.ptr.getStrong());
        }
    };

    if (entry.isCached())
    {
        if (shouldReplaceCached())
        {
            entry.ptr = data;
        }
        else if constexpr (!replaceCached)
        {
            data = entry.ptr.getStrong();
        }

        return true;
    }

    auto const cachedData = entry.lock();

    if (cachedData)
    {
        if (shouldReplaceCached())
        {
            entry.ptr = data;
        }
        else if constexpr (!replaceCached)
        {
            entry.ptr.convertToStrong();
            data = cachedData;
        }

        ++cacheCount_;
        return true;
    }

    entry.ptr = data;
    ++cacheCount_;

    return false;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalize(key_type const& key, SharedPointerType& data, Callback&& replaceCallback)
{
    return canonicalizeImpl(
        key, data, detail::ReplaceDynamically{}, std::forward<Callback>(replaceCallback));
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeReplaceCache(key_type const& key, SharedPointerType const& data)
{
    return canonicalizeImpl(key, data, detail::ReplaceCached{});
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeReplaceClient(key_type const& key, SharedPointerType& data)
{
    return canonicalizeImpl(key, data, detail::ReplaceClient{});
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeReplaceClientBatch(Callback&& f)
{
    std::scoped_lock<MutexType> const lock(mutex_);
    std::forward<Callback>(f)([&](key_type const& key, SharedPointerType& data) {
        return canonicalizeImpl(lock, key, data, detail::ReplaceClient{});
    });
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    tryCanonicalizeReplaceClientBatch(Callback&& f)
{
    // During a scan, gives up rather than wait for the scan's chunk to finish.
    if (scans_.load() > 0)
    {
        if (!mutex_.try_lock())
            return false;
    }
    else
    {
        mutex_.lock();
    }
    std::scoped_lock<MutexType> const lock(std::adopt_lock, mutex_);
    std::forward<Callback>(f)([&](key_type const& key, SharedPointerType& data) {
        return canonicalizeImpl(lock, key, data, detail::ReplaceClient{});
    });
    return true;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline SharedPointerType
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    fetch(key_type const& key)
{
    std::scoped_lock<MutexType> const l(mutex_);
    auto ret = initialFetch(key, l);
    if (!ret)
        ++misses_;
    return ret;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class ReturnType>
inline auto
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    insert(key_type const& key, T const& value) -> ReturnType
    requires(!IsKeyCache)
{
    static_assert(
        std::is_same_v<std::shared_ptr<T>, SharedPointerType> ||
        std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>);

    if constexpr (std::is_same_v<std::shared_ptr<T>, SharedPointerType>)
    {
        auto p = std::make_shared<T>(std::cref(value));
        return canonicalizeReplaceClient(key, p);
    }
    if constexpr (std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>)
    {
        auto p = intr_ptr::makeShared<T>(std::cref(value));
        return canonicalizeReplaceClient(key, p);
    }
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class ReturnType>
inline auto
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    insert(key_type const& key) -> ReturnType
    requires IsKeyCache
{
    std::scoped_lock const lock(mutex_);
    ClockType::time_point const now(clock_.now());
    auto [it, inserted] = cache_.emplace(
        std::piecewise_construct, std::forward_as_tuple(key), std::forward_as_tuple(now));
    if (!inserted)
        it->second.lastAccess = now;
    return inserted;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    retrieve(key_type const& key, T& data)
{
    // retrieve the value of the stored data
    auto const entry = fetch(key);

    if (!entry)
        return false;

    data = *entry;
    return true;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline auto
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getKeys() const -> std::vector<key_type>
{
    ScanGuard const scan(scans_);
    std::vector<key_type> v;

    // Caps the reserve retries; past the cap one reservation is made under the lock.
    std::size_t allocationIterations = 0;
    std::unique_lock lock(mutex_, std::defer_lock);

    // Copies one partition per lock hold.
    for (std::size_t p = 0; p < cache_.partitions(); ++p)
    {
        lock.lock();
        auto const& partition = cache_.map()[p];

        // Keys still to copy: this partition and every later one.
        auto const needed = [&] {
            std::size_t n = v.size();
            for (std::size_t q = p; q < cache_.partitions(); ++q)
                n += cache_.map()[q].size();
            return n;
        };

        for (auto size = needed(); v.capacity() < size && allocationIterations < 20;
             size = needed())
        {
            ScopeUnlock const unlock(lock);
            if (allocationIterations > 0)
            {
                JLOG(journal_.info())
                    << "getKeys(): Cache grew beyond allocated capacity after "
                    << allocationIterations << " prior attempt(s). Have " << v.capacity()
                    << ", need " << size << ". Retrying allocation";
            }
            // Reserves the needed size plus an extra that grows with each retry, up to double.
            constexpr std::size_t baseShift = 5;
            auto const bufferOffset = std::min(allocationIterations, std::size_t{baseShift});
            auto const bufferShift = baseShift - bufferOffset;
            size += (size >> bufferShift) + 1;
            v.reserve(size);
            ++allocationIterations;
        }
        if (v.capacity() < v.size() + partition.size())
        {
            // LCOV_EXCL_START
            UNREACHABLE("xrpl::TaggedCache::getKeys(): failed to allocate sufficient capacity");
            v.reserve(v.size() + partition.size());
            // LCOV_EXCL_STOP
        }
        XRPL_ASSERT(lock.owns_lock(), "xrpl::TaggedCache::getKeys(): owns lock");
        XRPL_ASSERT(
            v.capacity() >= v.size() + partition.size(),
            "xrpl::TaggedCache::getKeys(): sufficient capacity");
        for (auto const& entry : partition)
            v.push_back(entry.first);
        lock.unlock();
    }

    return v;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline double
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    rate() const
{
    std::scoped_lock const lock(mutex_);
    auto const tot = hits_ + misses_;
    if (tot == 0)
        return 0;
    return double(hits_) / tot;
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Handler>
inline SharedPointerType
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    fetch(key_type const& digest, Handler const& h)
{
    {
        std::scoped_lock const l(mutex_);
        if (auto ret = initialFetch(digest, l))
            return ret;
    }

    auto const sle = h();
    if (!sle)
        return {};

    std::scoped_lock const l(mutex_);
    ++misses_;
    auto const [it, inserted] = cache_.emplace(digest, Entry(clock_.now(), std::move(sle)));
    if (inserted)
    {
        ++cacheCount_;
    }
    else
    {
        it->second.touch(clock_.now());
    }
    return it->second.ptr.getStrong();
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Handler>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    fetchBatch(
        std::span<key_type const> digests,
        std::span<SharedPointerType> out,
        Handler const& h)
{
    XRPL_ASSERT(digests.size() == out.size(), "xrpl::TaggedCache::fetchBatch : one output per key");
    std::vector<std::size_t> missed;
    {
        std::scoped_lock const l(mutex_);
        for (std::size_t i = 0; i < digests.size(); ++i)
        {
            out[i] = initialFetch(digests[i], l);
            if (!out[i])
                missed.push_back(i);
        }
    }
    if (missed.empty())
        return;

    for (auto const i : missed)
        out[i] = h(i);

    std::scoped_lock const l(mutex_);
    for (auto const i : missed)
    {
        if (!out[i])
            continue;
        ++misses_;
        auto const [it, inserted] = cache_.emplace(digests[i], Entry(clock_.now(), out[i]));
        if (inserted)
        {
            ++cacheCount_;
        }
        else
        {
            it->second.touch(clock_.now());
        }
        out[i] = it->second.ptr.getStrong();
    }
}
// End CachedSLEs functions.

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    fetchAndModify(key_type const& key, Callback&& callback)
{
    static_assert(
        !IsKeyCache, "fetchAndModify is only supported for value caches, not key-only caches");
    static_assert(
        std::is_same_v<std::shared_ptr<T>, SharedPointerType> ||
            std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>,
        "fetchAndModify requires std::shared_ptr<T> or intr_ptr::SharedPtr<T>");

    std::scoped_lock<MutexType> const lock(mutex_);

    // Same pointer-type dispatch as insert(): the placeholder must have exactly
    // SharedPointerType so canonicalizeImpl can write the cached pointer back.
    SharedPointerType entry = [] {
        if constexpr (std::is_same_v<std::shared_ptr<T>, SharedPointerType>)
        {
            return std::make_shared<T>();
        }
        else
        {
            return intr_ptr::makeShared<T>();
        }
    }();
    canonicalizeImpl(lock, key, entry, detail::ReplaceClient{});

    ALWAYS(
        entry != nullptr, "xrpl::TaggedCache::fetchAndModify : entry present after canonicalize");

    callback(*entry);
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline SharedPointerType
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    initialFetch(key_type const& key, std::scoped_lock<MutexType> const& l)
{
    auto const cit = cache_.find(key);
    if (cit == cache_.end())
        return {};

    Entry& entry = cit->second;
    if (entry.isCached())
    {
        ++hits_;
        entry.touch(clock_.now());
        return entry.ptr.getStrong();
    }
    entry.ptr = entry.lock();
    if (entry.isCached())
    {
        // independent of cache size, so not counted as a hit
        ++cacheCount_;
        entry.touch(clock_.now());
        return entry.ptr.getStrong();
    }

    cache_.erase(cit);
    return {};
}

template <
    class Key,
    class T,
    bool IsKeyCache,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, IsKeyCache, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    collectMetrics()
{
    stats_.size.set(getCacheSize());

    {
        beast::insight::Gauge::value_type hitRate(0);
        {
            std::scoped_lock const lock(mutex_);
            auto const total(hits_ + misses_);
            if (total != 0)
                hitRate = (hits_ * 100) / total;
        }
        stats_.hitRate.set(hitRate);
    }
}

}  // namespace xrpl
