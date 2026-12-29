#include <xrpl/basics/TaggedCache.h>

#include <xrpl/basics/IntrusivePointer.h>
#include <xrpl/basics/IntrusiveRefCounts.h>
#include <xrpl/basics/SharedWeakCachePointer.h>
#include <xrpl/basics/TaggedCache.ipp>  // IWYU pragma: keep
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/Protocol.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <numeric>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace xrpl {

struct TaggedCacheTestBase : public ::testing::Test
{
    using Key = LedgerIndex;

    // A single `++clock` plus a sweep is enough to age any entry out.
    static constexpr std::chrono::seconds kExpiration{1};
    static constexpr int kTargetSize = 1;

    beast::Journal const journal{TestSink::instance()};
    TestStopwatch clock;  ///< ManualClock starts at zero
};

struct TaggedCacheTest : public TaggedCacheTestBase
{
    using Value = std::string;
    using Cache = TaggedCache<Key, Value>;

    Cache cache{"test", kTargetSize, kExpiration, clock, journal};
};

TEST_F(TaggedCacheTest, insert_then_retrieve)
{
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);

    EXPECT_FALSE(cache.insert(1, "one"));
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 1);

    std::string retrieved;
    EXPECT_TRUE(cache.retrieve(1, retrieved));
    EXPECT_EQ(retrieved, "one");
}

TEST_F(TaggedCacheTest, sweep_purges_an_aged_entry)
{
    EXPECT_FALSE(cache.insert(1, "one"));

    ++clock;
    cache.sweep();

    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);
}

TEST_F(TaggedCacheTest, sweep_keeps_tracking_an_entry_a_caller_still_holds)
{
    EXPECT_FALSE(cache.insert(2, "two"));
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 1);

    {
        // Scope is load-bearing: the entry survives the sweep only while this
        // pointer is alive.
        auto const held = cache.fetch(2);
        EXPECT_NE(held, nullptr);

        ++clock;
        cache.sweep();
        EXPECT_EQ(cache.getCacheSize(), 0);
        EXPECT_EQ(cache.getTrackSize(), 1);
    }

    ++clock;
    cache.sweep();
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);
}

TEST_F(TaggedCacheTest, canonicalize_replace_client_hands_back_the_cached_object)
{
    EXPECT_FALSE(cache.insert(3, "three"));

    {
        // Scope is load-bearing: both pointers must die before the sweep below.
        auto const cached = cache.fetch(3);
        auto candidate = std::make_shared<Value>("three");
        cache.canonicalizeReplaceClient(3, candidate);

        EXPECT_EQ(cached.get(), candidate.get());
    }

    // Canonicalizing left no lingering reference, so the entry still ages out.
    ++clock;
    cache.sweep();
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);
}

TEST_F(TaggedCacheTest, canonicalize_replace_client_batch_acts_as_each_call)
{
    EXPECT_FALSE(cache.insert(3, "three"));
    auto const cached = cache.fetch(3);
    auto candidate = std::make_shared<Value>("three");
    auto const added = std::make_shared<Value>("four");
    auto fresh = added;

    cache.canonicalizeReplaceClientBatch([&](auto const& canonicalize) {
        EXPECT_TRUE(canonicalize(3, candidate));
        EXPECT_FALSE(canonicalize(4, fresh));
        // An entry inserted earlier in the batch is canonical for the rest of it.
        auto again = std::make_shared<Value>("four");
        EXPECT_TRUE(canonicalize(4, again));
        EXPECT_EQ(again.get(), added.get());
    });

    EXPECT_EQ(candidate.get(), cached.get());
    EXPECT_EQ(fresh.get(), added.get());
    EXPECT_EQ(cache.fetch(4).get(), added.get());
    EXPECT_EQ(cache.getCacheSize(), 2);
}

TEST_F(TaggedCacheTest, fetch_with_handler_counts_the_entry_it_caches)
{
    auto const two = cache.fetch(2, [] { return std::make_shared<Value>("two"); });
    ASSERT_TRUE(two);
    EXPECT_EQ(cache.fetch(2).get(), two.get());
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 1);
}

TEST_F(TaggedCacheTest, fetch_batch_acts_as_each_fetch)
{
    EXPECT_FALSE(cache.insert(1, "one"));
    auto const one = cache.fetch(1);
    std::vector<Key> const keys{1, 2, 3};
    std::vector<std::shared_ptr<Value>> out(keys.size());
    std::vector<std::size_t> built;

    // The handler runs for each key not cached; a null entry is not cached.
    cache.fetchBatch(keys, out, [&](std::size_t i) -> std::shared_ptr<Value> {
        built.push_back(i);
        if (keys[i] == 2)
            return std::make_shared<Value>("two");
        return nullptr;
    });

    EXPECT_EQ(built, (std::vector<std::size_t>{1, 2}));
    EXPECT_EQ(out[0].get(), one.get());
    ASSERT_TRUE(out[1]);
    EXPECT_EQ(*out[1], "two");
    EXPECT_EQ(cache.fetch(2).get(), out[1].get());
    EXPECT_FALSE(out[2]);
    EXPECT_FALSE(cache.fetch(3));
    EXPECT_EQ(cache.getCacheSize(), 2);
}

TEST_F(TaggedCacheTest, canonicalize_replace_client_revives_a_swept_entry)
{
    EXPECT_FALSE(cache.insert(4, "four"));
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 1);

    {
        // Scope is load-bearing: the final sweep must see nothing held.
        auto const held = cache.fetch(4);
        EXPECT_NE(held, nullptr);
        // Fetching does not disturb the counts.
        EXPECT_EQ(cache.getCacheSize(), 1);
        EXPECT_EQ(cache.getTrackSize(), 1);

        ++clock;
        cache.sweep();
        EXPECT_EQ(cache.getCacheSize(), 0);
        EXPECT_EQ(cache.getTrackSize(), 1);

        auto candidate = std::make_shared<Value>("four");
        EXPECT_TRUE(cache.canonicalizeReplaceClient(4, candidate));
        EXPECT_EQ(cache.getCacheSize(), 1);
        EXPECT_EQ(cache.getTrackSize(), 1);

        EXPECT_EQ(held.get(), candidate.get());
    }

    ++clock;
    cache.sweep();
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);
}

TEST_F(TaggedCacheTest, canonicalize_replace_cache_installs_the_new_object)
{
    EXPECT_FALSE(cache.insert(5, "five"));
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.size(), 1);

    {
        // Scope is load-bearing: the final sweep must see nothing held.
        auto const held = cache.fetch(5);
        EXPECT_NE(held, nullptr);
        // Fetching does not disturb the counts.
        EXPECT_EQ(cache.getCacheSize(), 1);
        EXPECT_EQ(cache.size(), 1);

        ++clock;
        cache.sweep();
        EXPECT_EQ(cache.getCacheSize(), 0);
        EXPECT_EQ(cache.size(), 1);

        auto const replacement = std::make_shared<Value>("five_2");
        EXPECT_TRUE(cache.canonicalizeReplaceCache(5, replacement));
        EXPECT_EQ(cache.getCacheSize(), 1);
        EXPECT_EQ(cache.size(), 1);

        // Unlike ReplaceClient, the caller's object wins and the old one is
        // left untouched in the caller's hands.
        EXPECT_NE(held.get(), replacement.get());
        EXPECT_EQ(*replacement, "five_2");

        auto const refetched = cache.fetch(5);
        EXPECT_NE(refetched, nullptr);
        EXPECT_EQ(refetched.get(), replacement.get());
        EXPECT_NE(refetched.get(), held.get());
    }

    ++clock;
    cache.sweep();
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.size(), 0);
}

namespace {

struct TestRefCountObject : IntrusiveRefCounts
{
    std::string data;

    // Needed to support weak intrusive pointers
    virtual void
    partialDestructor()
    {
    }

    TestRefCountObject() = default;
    explicit TestRefCountObject(std::string data) : data(std::move(data))
    {
    }

    bool
    operator==(std::string const& other) const
    {
        return data == other;
    }
};

}  // namespace

struct IntrusiveTaggedCacheTest : public TaggedCacheTestBase
{
    using IntrPtrCache = TaggedCache<
        Key,
        TestRefCountObject,
        /*IsKeyCache*/ false,
        intr_ptr::SharedWeakUnionPtr<TestRefCountObject>,
        intr_ptr::SharedPtr<TestRefCountObject>>;

    IntrPtrCache intrPtrCache{"IntrPtrTest", kTargetSize, kExpiration, clock, journal};
};

TEST_F(IntrusiveTaggedCacheTest, canonicalize_replace_cache_replaces_the_entry)
{
    intrPtrCache.canonicalizeReplaceCache(1, intr_ptr::makeShared<TestRefCountObject>("one"));
    EXPECT_EQ(intrPtrCache.getCacheSize(), 1);
    EXPECT_EQ(intrPtrCache.size(), 1);

    intrPtrCache.canonicalizeReplaceCache(
        1, intr_ptr::makeShared<TestRefCountObject>("one_replaced"));
    EXPECT_EQ(*intrPtrCache.fetch(1), "one_replaced");
}

TEST_F(IntrusiveTaggedCacheTest, canonicalize_replace_cache_replaces_a_swept_entry)
{
    intrPtrCache.canonicalizeReplaceCache(1, intr_ptr::makeShared<TestRefCountObject>("one"));

    // Load-bearing: without this the sweep drops the entry and size() is 0.
    auto const held = intrPtrCache.fetch(1);

    ++clock;
    intrPtrCache.sweep();
    EXPECT_EQ(intrPtrCache.getCacheSize(), 0);
    EXPECT_EQ(intrPtrCache.size(), 1);

    intrPtrCache.canonicalizeReplaceCache(
        1, intr_ptr::makeShared<TestRefCountObject>("one_replaced_2"));
    EXPECT_EQ(*intrPtrCache.fetch(1), "one_replaced_2");
}

TEST_F(IntrusiveTaggedCacheTest, an_entry_can_be_reinserted_after_del)
{
    intrPtrCache.canonicalizeReplaceCache(1, intr_ptr::makeShared<TestRefCountObject>("one"));

    // Nothing else holds the entry, so del() drops it from the map too.
    EXPECT_TRUE(intrPtrCache.del(1, true));
    EXPECT_EQ(intrPtrCache.getCacheSize(), 0);
    EXPECT_EQ(intrPtrCache.size(), 0);

    intrPtrCache.canonicalizeReplaceCache(
        1, intr_ptr::makeShared<TestRefCountObject>("one_replaced_3"));
    EXPECT_EQ(*intrPtrCache.fetch(1), "one_replaced_3");
}

TEST_F(IntrusiveTaggedCacheTest, an_expired_weak_entry_is_replaced_after_del)
{
    intrPtrCache.canonicalizeReplaceCache(1, intr_ptr::makeShared<TestRefCountObject>("one"));
    {
        // While held, del() only demotes the entry to a weak pointer, so it
        // stays in the map and expires once this scope releases it.
        auto const held = intrPtrCache.fetch(1);
        EXPECT_TRUE(intrPtrCache.del(1, true));
        EXPECT_EQ(intrPtrCache.getCacheSize(), 0);
        EXPECT_EQ(intrPtrCache.size(), 1);
    }

    EXPECT_FALSE(intrPtrCache.canonicalizeReplaceCache(
        1, intr_ptr::makeShared<TestRefCountObject>("one_replaced")));
    EXPECT_EQ(intrPtrCache.getCacheSize(), 1);
    EXPECT_EQ(intrPtrCache.size(), 1);
    EXPECT_EQ(*intrPtrCache.fetch(1), "one_replaced");
}

TEST_F(IntrusiveTaggedCacheTest, sweep_empties_the_cache_once_nothing_is_held)
{
    intrPtrCache.canonicalizeReplaceCache(1, intr_ptr::makeShared<TestRefCountObject>("one"));

    ++clock;
    intrPtrCache.sweep();
    EXPECT_EQ(intrPtrCache.getCacheSize(), 0);
    EXPECT_EQ(intrPtrCache.size(), 0);
}

TEST_F(TaggedCacheTest, fetch_and_modify_revives_a_swept_entry)
{
    cache.fetchAndModify(1, [](std::string& v) { v = "one"; });
    auto const held = cache.fetch(1);
    ASSERT_NE(held, nullptr);

    ++clock;
    cache.sweep();
    EXPECT_EQ(cache.getCacheSize(), 0);  // demoted to weak
    EXPECT_EQ(cache.getTrackSize(), 1);  // still tracked while `held` is alive

    cache.fetchAndModify(1, [](std::string& v) { v += "_modified"; });
    EXPECT_EQ(*held, "one_modified");    // the same object was mutated
    EXPECT_EQ(cache.getCacheSize(), 1);  // and promoted back to strong
    EXPECT_EQ(cache.getTrackSize(), 1);
    EXPECT_EQ(cache.fetch(1).get(), held.get());
}

TEST_F(TaggedCacheTest, fetch_and_modify_replaces_an_expired_entry)
{
    cache.fetchAndModify(1, [](std::string& v) { v = "one"; });
    {
        auto const held = cache.fetch(1);
        ASSERT_NE(held, nullptr);
        ++clock;
        cache.sweep();
        EXPECT_EQ(cache.getCacheSize(), 0);
        EXPECT_EQ(cache.getTrackSize(), 1);
    }
    // The weak entry is now expired but has not been erased by a sweep yet.
    std::string observed = "unset";
    cache.fetchAndModify(1, [&observed](std::string& v) {
        observed = v;
        v = "two";
    });
    EXPECT_EQ(observed, "");  // a fresh, default-constructed object
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 1);
    EXPECT_EQ(*cache.fetch(1), "two");
}

TEST_F(IntrusiveTaggedCacheTest, fetch_and_modify_supports_intrusive_pointers)
{
    // Miss: the placeholder is built with intr_ptr::makeShared and installed.
    intrPtrCache.fetchAndModify(1, [](TestRefCountObject& v) { v.data = "one"; });
    EXPECT_EQ(intrPtrCache.getCacheSize(), 1);
    EXPECT_EQ(intrPtrCache.getTrackSize(), 1);

    auto const held = intrPtrCache.fetch(1);
    ASSERT_NE(held, nullptr);
    EXPECT_EQ(*held, "one");

    // Hit: the cached object is mutated in place, no new entry.
    intrPtrCache.fetchAndModify(1, [](TestRefCountObject& v) { v.data += "_modified"; });
    EXPECT_EQ(*held, "one_modified");
    EXPECT_EQ(intrPtrCache.getCacheSize(), 1);
    EXPECT_EQ(intrPtrCache.fetch(1).get(), held.get());
}

TEST_F(TaggedCacheTest, fetch_and_modify)
{
    using namespace std::chrono_literals;
    beast::Journal const journal{TestSink::instance()};

    TestStopwatch clock;
    clock.set(0);

    struct MutableValue
    {
        int counter = 0;
        std::string name;
    };

    using Key = LedgerIndex;
    using MutCache = TaggedCache<Key, MutableValue>;

    MutCache mc("mutable_test", 2, 2s, clock, journal);

    // A. Insert on miss: fetchAndModify creates entry and mutates it.
    mc.fetchAndModify(5, [](MutableValue& v) {
        v.counter = 42;
        v.name = "initial";
    });

    EXPECT_EQ(mc.getCacheSize(), 1);
    EXPECT_EQ(mc.getTrackSize(), 1);

    // Verify the mutation persisted.
    auto const p1 = mc.fetch(5);
    ASSERT_NE(p1, nullptr);
    EXPECT_EQ(p1->counter, 42);
    EXPECT_EQ(p1->name, "initial");

    // Keep a second strong pointer to verify in-place modification.
    auto const p2 = mc.fetch(5);
    ASSERT_NE(p2, nullptr);
    EXPECT_EQ(p1.get(), p2.get());  // Same object

    // B. Modify existing object on hit.
    mc.fetchAndModify(5, [](MutableValue& v) {
        v.counter += 10;
        v.name = "modified";
    });

    // No new entry was created.
    EXPECT_EQ(mc.getCacheSize(), 1);
    EXPECT_EQ(mc.getTrackSize(), 1);

    // The same object was mutated (both strong pointers see the change).
    EXPECT_EQ(p1->counter, 52);
    EXPECT_EQ(p1->name, "modified");
    EXPECT_EQ(p2->counter, 52);

    // Fresh fetch returns the same object identity.
    auto const p3 = mc.fetch(5);
    ASSERT_NE(p3, nullptr);
    EXPECT_EQ(p3.get(), p1.get());
    EXPECT_EQ(p3->counter, 52);
}

namespace {

// A recursive mutex that counts its lock() calls and the locks held now.
class CountingRecursiveMutex
{
public:
    static inline std::atomic<std::size_t> locks{0};
    static inline std::atomic<int> held{0};

    void
    lock()
    {
        mutex_.lock();
        ++locks;
        ++held;
    }

    bool
    try_lock()
    {
        if (!mutex_.try_lock())
            return false;
        ++locks;
        ++held;
        return true;
    }

    void
    unlock()
    {
        --held;
        mutex_.unlock();
    }

private:
    std::recursive_mutex mutex_;
};

}  // namespace

struct CountingMutexTaggedCacheTest : public TaggedCacheTestBase
{
    using Value = std::string;
    using Cache = TaggedCache<
        Key,
        Value,
        /*IsKeyCache*/ false,
        SharedWeakCachePointer<Value>,
        std::shared_ptr<Value>,
        HardenedHash<>,
        std::equal_to<>,
        CountingRecursiveMutex>;

    // Buckets the sweep walks per lock hold.
    static constexpr std::size_t kSweepChunkBuckets = 1024;

    Cache cache{"counting", kTargetSize, kExpiration, clock, journal};

    // Same partitioning and insertion order as the cache, so the same bucket counts.
    HardenedPartitionedHashMap<Key, int, HardenedHash<>> mirror;

    void
    insert(Key key, Value const& value)
    {
        EXPECT_FALSE(cache.insert(key, value));
        mirror.emplace(key, 0);
    }
};

TEST_F(CountingMutexTaggedCacheTest, sweep_releases_the_lock_between_chunks_of_buckets)
{
    constexpr Key agedEntries = 300'000;
    constexpr Key heldKey = 0;
    constexpr Key freshKey = agedEntries;

    for (Key key = 0; key < agedEntries; ++key)
        insert(key, "aged");
    auto const held = cache.fetch(heldKey);
    ASSERT_NE(held, nullptr);

    ++clock;
    insert(freshKey, "fresh");

    // One lock for the expiry time plus one per chunk of each partition.
    std::size_t chunkLocks = 1;
    for (auto const& partition : mirror.map())
        chunkLocks += (partition.bucket_count() + kSweepChunkBuckets - 1) / kSweepChunkBuckets;
    ASSERT_GT(chunkLocks, 1 + mirror.partitions());

    CountingRecursiveMutex::locks = 0;
    cache.sweep();
    EXPECT_GE(CountingRecursiveMutex::locks.load(), chunkLocks);

    // Only the fresh entry stays cached; the held entry is tracked as weak.
    EXPECT_EQ(cache.getCacheSize(), 1);
    EXPECT_EQ(cache.getTrackSize(), 2);
    EXPECT_FALSE(cache.fetch(1));
    EXPECT_EQ(*cache.fetch(freshKey), "fresh");
    EXPECT_EQ(cache.fetch(heldKey).get(), held.get());
}

TEST_F(CountingMutexTaggedCacheTest, get_keys_locks_once_per_partition)
{
    constexpr Key entries = 1'000;
    for (Key key = 0; key < entries; ++key)
        insert(key, "value");

    CountingRecursiveMutex::locks = 0;
    auto keys = cache.getKeys();
    EXPECT_GE(CountingRecursiveMutex::locks.load(), mirror.partitions());

    std::ranges::sort(keys);
    std::vector<Key> expected(entries);
    std::ranges::iota(expected, Key{0});
    EXPECT_EQ(keys, expected);
}

TEST_F(CountingMutexTaggedCacheTest, visit_keys_calls_back_once_per_partition_without_the_lock)
{
    constexpr Key entries = 1'000;
    for (Key key = 0; key < entries; ++key)
        insert(key, "value");

    std::size_t callbacks = 0;
    std::size_t lockedCallbacks = 0;
    std::vector<Key> visited;
    cache.visitKeys([&](std::span<Key const> keys) {
        ++callbacks;
        if (CountingRecursiveMutex::held.load() != 0)
            ++lockedCallbacks;
        visited.insert(visited.end(), keys.begin(), keys.end());
        return true;
    });
    EXPECT_EQ(callbacks, mirror.partitions());
    EXPECT_EQ(lockedCallbacks, 0u);

    auto keys = cache.getKeys();
    std::ranges::sort(keys);
    std::ranges::sort(visited);
    EXPECT_EQ(visited, keys);

    // Returning false from the first callback ends the walk.
    std::size_t stoppedCallbacks = 0;
    cache.visitKeys([&](std::span<Key const>) {
        ++stoppedCallbacks;
        return false;
    });
    EXPECT_EQ(stoppedCallbacks, 1u);
}

namespace {

// A recursive mutex whose lock() can pause, per thread, while holding the lock.
class PausingRecursiveMutex : public std::recursive_mutex
{
public:
    // This thread's lock() calls and try_lock() calls that took the lock, so far.
    static inline thread_local int locks = 0;
    // This thread's counted call that pauses, counting from 1; 0 means none.
    static inline thread_local int pauseAt = 0;
    // Counted down by this thread's first lock() call, before it waits for the lock.
    static inline thread_local std::latch* entered = nullptr;
    static inline thread_local std::latch* paused = nullptr;
    static inline thread_local std::latch* resume = nullptr;

    void
    lock()
    {
        if (locks == 0 && entered != nullptr)
            entered->count_down();
        std::recursive_mutex::lock();
        ++locks;
        if (locks == pauseAt)
        {
            paused->count_down();
            resume->wait();
        }
    }

    bool
    try_lock()
    {
        if (!std::recursive_mutex::try_lock())
            return false;
        ++locks;
        if (locks == pauseAt)
        {
            paused->count_down();
            resume->wait();
        }
        return true;
    }
};

}  // namespace

struct PausingMutexTaggedCacheTest : public TaggedCacheTestBase
{
    using Value = std::string;
    using Cache = TaggedCache<
        Key,
        Value,
        /*IsKeyCache*/ false,
        SharedWeakCachePointer<Value>,
        std::shared_ptr<Value>,
        HardenedHash<>,
        std::equal_to<>,
        PausingRecursiveMutex>;

    static constexpr Key kEntries = 100;
    static constexpr Key kNewKey = kEntries;
    static constexpr std::chrono::seconds kBound{2};

    Cache cache{"pausing", kTargetSize, kExpiration, clock, journal};

    PausingMutexTaggedCacheTest()
    {
        for (Key key = 0; key < kEntries; ++key)
            EXPECT_FALSE(cache.insert(key, "value"));
    }

    // Runs `work` on a new thread whose `pauseAt`th lock() holds the lock until `resume`.
    template <class Work>
    static std::thread
    startPaused(int pauseAt, std::latch& paused, std::latch& resume, Work work)
    {
        return std::thread([pauseAt, &paused, &resume, work] {
            PausingRecursiveMutex::pauseAt = pauseAt;
            PausingRecursiveMutex::paused = &paused;
            PausingRecursiveMutex::resume = &resume;
            work();
        });
    }

    // Starts tryCanonicalizeReplaceClientBatch on another thread; it inserts kNewKey.
    std::future<bool>
    startBatch(std::atomic<bool>& ran)
    {
        return std::async(std::launch::async, [this, &ran] {
            return cache.tryCanonicalizeReplaceClientBatch([&](auto const& canonicalize) {
                ran = true;
                auto data = std::make_shared<Value>("new");
                canonicalize(kNewKey, data);
            });
        });
    }

    // Asserts the batch returned false within kBound without changing the cache.
    void
    expectSkipped(bool returned, std::future<bool>& result, std::atomic<bool> const& ran)
    {
        ASSERT_TRUE(returned);
        EXPECT_FALSE(result.get());
        EXPECT_FALSE(ran);
        EXPECT_EQ(cache.size(), kEntries);
        EXPECT_EQ(cache.getCacheSize(), kEntries);
        EXPECT_FALSE(cache.fetch(kNewKey));
    }
};

TEST_F(PausingMutexTaggedCacheTest, try_batch_returns_false_while_a_scan_holds_the_lock)
{
    std::latch paused{1};
    std::latch resume{1};
    // The sweep's first lock computes the expiry time; the second is its first chunk.
    auto sweeper = startPaused(2, paused, resume, [this] { cache.sweep(); });
    paused.wait();

    std::atomic<bool> ran{false};
    auto result = startBatch(ran);
    bool const returned = result.wait_for(kBound) == std::future_status::ready;
    resume.count_down();
    sweeper.join();

    expectSkipped(returned, result, ran);
}

TEST_F(PausingMutexTaggedCacheTest, try_batch_returns_false_after_an_overlapping_scan_ends)
{
    PausingRecursiveMutex::locks = 0;
    std::ignore = cache.getKeys();
    int const getKeysLocks = PausingRecursiveMutex::locks;

    // The first scan holds the lock at its last lock() call.
    std::latch firstPaused{1};
    std::latch firstResume{1};
    auto first = startPaused(
        getKeysLocks, firstPaused, firstResume, [this] { std::ignore = cache.getKeys(); });
    firstPaused.wait();

    // The second scan starts and waits for the lock, then holds it at its first chunk.
    std::latch secondEntered{1};
    std::latch secondPaused{1};
    std::latch secondResume{1};
    auto second = startPaused(2, secondPaused, secondResume, [this, &secondEntered] {
        PausingRecursiveMutex::entered = &secondEntered;
        cache.sweep();
    });
    secondEntered.wait();

    firstResume.count_down();
    first.join();
    secondPaused.wait();

    std::atomic<bool> ran{false};
    auto result = startBatch(ran);
    bool const returned = result.wait_for(kBound) == std::future_status::ready;
    secondResume.count_down();
    second.join();

    expectSkipped(returned, result, ran);
}

TEST_F(PausingMutexTaggedCacheTest, try_batch_waits_for_a_lock_held_outside_a_scan)
{
    std::latch paused{1};
    std::latch resume{1};
    auto holder = startPaused(1, paused, resume, [this] { cache.fetch(0); });
    paused.wait();

    std::atomic<bool> ran{false};
    auto result = startBatch(ran);
    bool const waited =
        result.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
    resume.count_down();
    holder.join();

    EXPECT_TRUE(waited);
    ASSERT_EQ(result.wait_for(kBound), std::future_status::ready);
    EXPECT_TRUE(result.get());
    EXPECT_TRUE(ran);
    EXPECT_EQ(cache.size(), kEntries + 1);
    EXPECT_EQ(*cache.fetch(kNewKey), "new");
}

namespace {

// A cache pointer whose isWeak() does about kSpin of CPU work on a thread that sets `spinning`.
// The sweep asks each entry whether it is weak, so on that thread it works on the CPU for each
// entry while it holds the lock.
template <class T>
struct SpinningCachePointer : SharedWeakCachePointer<T>
{
    using SharedWeakCachePointer<T>::SharedWeakCachePointer;
    using SharedWeakCachePointer<T>::operator=;

    static constexpr std::chrono::microseconds kSpin{1};
    static inline thread_local bool spinning = false;

    [[nodiscard]] bool
    isWeak() const
    {
        if (spinning)
        {
            auto const until = std::chrono::steady_clock::now() + kSpin;
            while (std::chrono::steady_clock::now() < until)
            {
            }
        }
        return SharedWeakCachePointer<T>::isWeak();
    }
};

// A recursive mutex that, as glibc's mutex, gives no handoff: unlock() wakes one waiter, and
// that waiter takes the lock only if no other thread took it before the waiter ran.
class NoHandoffRecursiveMutex
{
public:
    void
    lock()
    {
        std::unique_lock guard(state_);
        if (!take())
        {
            unlocked_.wait(guard, [this] { return owner_ == std::thread::id{}; });
            take();
        }
    }

    bool
    try_lock()
    {
        std::scoped_lock const guard(state_);
        return take();
    }

    void
    unlock()
    {
        {
            std::scoped_lock const guard(state_);
            if (--depth_ != 0)
                return;
            owner_ = std::thread::id{};
        }
        unlocked_.notify_one();
    }

private:
    // Takes the lock if this thread holds it or nobody does. The caller holds state_.
    bool
    take()
    {
        auto const self = std::this_thread::get_id();
        if (owner_ != self && owner_ != std::thread::id{})
            return false;
        owner_ = self;
        ++depth_;
        return true;
    }

    std::mutex state_;
    std::condition_variable unlocked_;
    std::thread::id owner_;
    int depth_ = 0;
};

}  // namespace

struct BusyTaggedCacheTest : public TaggedCacheTestBase
{
    using Value = std::string;
    using Cache = TaggedCache<
        Key,
        Value,
        /*IsKeyCache*/ false,
        SpinningCachePointer<Value>,
        std::shared_ptr<Value>,
        HardenedHash<>,
        std::equal_to<>,
        NoHandoffRecursiveMutex>;

    static constexpr Key kEntries = 1'000'000;
    static constexpr std::size_t kFetchers = 8;

    Cache cache{"busy", kTargetSize, kExpiration, clock, journal};
};

// A busy node: a large cache, callers that fetch while the sweep runs, and a spinning thread on
// each core. The callers fetch first for kControl with no sweep, then during one sweep.
TEST_F(BusyTaggedCacheTest, fetches_keep_their_rate_during_a_sweep_on_busy_cores)
{
    using namespace std::chrono;
    constexpr milliseconds kControl{1000};
    constexpr milliseconds kLongestWait{250};
    enum Phase : std::uint8_t { control, sweep, after, phases };

    for (Key key = 0; key < kEntries; ++key)
        ASSERT_FALSE(cache.insert(key, "fresh"));

    std::atomic<bool> spin{true};
    std::vector<std::jthread> spinners;
    for (unsigned core = 0; core < std::max(1u, std::thread::hardware_concurrency()); ++core)
    {
        spinners.emplace_back([&spin] {
            while (spin.load(std::memory_order_relaxed))
            {
            }
        });
    }

    // Each fetcher asks for keys the cache does not hold, and counts its calls by phase.
    std::atomic<Phase> phase{control};
    std::latch started(kFetchers + 1);
    std::vector<steady_clock::duration> longest(kFetchers);
    std::vector<std::array<std::size_t, phases>> calls(kFetchers);
    std::vector<std::jthread> fetchers;
    for (std::size_t i = 0; i < kFetchers; ++i)
    {
        fetchers.emplace_back([&, i] {
            started.arrive_and_wait();
            for (Key key = kEntries + i;; key += kFetchers)
            {
                auto const during = phase.load();
                if (during == after)
                    break;
                auto const start = steady_clock::now();
                EXPECT_EQ(cache.fetch(key), nullptr);
                if (during == sweep)
                    longest[i] = std::max(longest[i], steady_clock::now() - start);
                ++calls[i][during];
            }
        });
    }

    started.arrive_and_wait();
    auto const controlStart = steady_clock::now();
    std::this_thread::sleep_for(kControl);
    SpinningCachePointer<Value>::spinning = true;
    auto const sweepStart = steady_clock::now();
    phase = sweep;
    cache.sweep();
    phase = after;
    auto const sweepEnd = steady_clock::now();
    SpinningCachePointer<Value>::spinning = false;
    fetchers.clear();
    spin = false;
    spinners.clear();

    // The sweep finished, and no entry was old enough to expire.
    EXPECT_EQ(cache.getCacheSize(), kEntries);

    auto const rate = [&](Phase p, steady_clock::duration took) {
        std::size_t total = 0;
        for (auto const& counts : calls)
            total += counts[p];
        return static_cast<double>(total) / duration<double>(took).count();
    };
    auto const controlRate = rate(control, sweepStart - controlStart);
    auto const sweepRate = rate(sweep, sweepEnd - sweepStart);
    auto const waited = duration_cast<milliseconds>(*std::ranges::max_element(longest));
    auto const swept = duration_cast<milliseconds>(sweepEnd - sweepStart);

    ASSERT_GT(swept, kControl / 2);
    EXPECT_GE(sweepRate, controlRate / 2)
        << "fetches per second: " << sweepRate << " during the sweep, " << controlRate
        << " without; sweep took " << swept.count() << " ms";
    EXPECT_LT(waited, kLongestWait) << "sweep took " << swept.count() << " ms";
}

}  // namespace xrpl
