#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Factory.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>
#include <nodestore/TestBase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::node_store {

namespace {

std::vector<std::string>
deferredBackends()
{
    return {"memory", "nudb"};
}

// Fetch every object of `batch` through asyncFetch and wait for the callbacks.
std::size_t
asyncFound(Database& db, Batch const& batch)
{
    std::mutex m;
    std::condition_variable cv;
    std::size_t done = 0;
    std::size_t found = 0;
    for (auto const& obj : batch)
    {
        db.asyncFetch(obj->getHash(), 1, [&, obj](std::shared_ptr<NodeObject> const& got) {
            std::scoped_lock const lock(m);
            if (got && isSame(got, obj))
                ++found;
            ++done;
            cv.notify_all();
        });
    }
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return done == batch.size(); });
    return found;
}

// Writes a CountingBackend saw, by kind.
struct WriteCounts
{
    std::mutex m;
    std::size_t singles = 0;
    std::size_t batches = 0;
    std::size_t largestBatch = 0;
    std::map<uint256, std::shared_ptr<NodeObject>> objects;
};

// A backend in memory that counts its single and batch writes.
class CountingBackend : public Backend
{
    WriteCounts& counts_;
    bool open_ = false;

public:
    explicit CountingBackend(WriteCounts& counts) : counts_(counts)
    {
    }

    std::string
    getName() override
    {
        return "counting";
    }

    void
    open(bool) override
    {
        open_ = true;
    }

    bool
    isOpen() override
    {
        return open_;
    }

    void
    close() override
    {
        open_ = false;
    }

    Status
    fetch(uint256 const& hash, std::shared_ptr<NodeObject>* pObject) override
    {
        std::scoped_lock const lock(counts_.m);
        auto const it = counts_.objects.find(hash);
        if (it == counts_.objects.end())
        {
            pObject->reset();
            return Status::NotFound;
        }
        *pObject = it->second;
        return Status::Ok;
    }

    void
    store(std::shared_ptr<NodeObject> const& object) override
    {
        std::scoped_lock const lock(counts_.m);
        ++counts_.singles;
        counts_.objects.emplace(object->getHash(), object);
    }

    void
    storeBatch(Batch const& batch) override
    {
        std::scoped_lock const lock(counts_.m);
        ++counts_.batches;
        counts_.largestBatch = std::max(counts_.largestBatch, batch.size());
        for (auto const& object : batch)
            counts_.objects.emplace(object->getHash(), object);
    }

    void
    sync() override
    {
    }

    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)>) override
    {
    }

    int
    getWriteLoad() override
    {
        return 0;
    }

    void
    setDeletePath() override
    {
    }

    [[nodiscard]] int
    fdRequired() const override
    {
        return 0;
    }
};

// Registers CountingBackend as NodeStore type "counting" for its lifetime.
class CountingFactory : public Factory
{
public:
    WriteCounts counts;

    CountingFactory()
    {
        Manager::instance().insert(*this);
    }

    CountingFactory(CountingFactory const&) = delete;
    CountingFactory&
    operator=(CountingFactory const&) = delete;

    ~CountingFactory() override
    {
        Manager::instance().erase(*this);
    }

    [[nodiscard]] std::string
    getName() const override
    {
        return "counting";
    }

    std::unique_ptr<Backend>
    createInstance(std::size_t, Section const&, std::size_t, Scheduler&, beast::Journal) override
    {
        return std::make_unique<CountingBackend>(counts);
    }
};

// Holds a SlowBackend's writes until the test releases them, or makes them throw.
struct WriteGate
{
    std::mutex m;
    std::condition_variable cv;
    std::size_t entered = 0;
    bool released = false;
    bool throws = false;
    std::map<uint256, std::shared_ptr<NodeObject>> objects;

    // Wait until `count` writes have reached the backend; false on timeout.
    bool
    waitEntered(std::size_t count)
    {
        std::unique_lock lock(m);
        return cv.wait_for(lock, std::chrono::seconds(30), [&] { return entered >= count; });
    }

    void
    release()
    {
        std::scoped_lock const lock(m);
        released = true;
        cv.notify_all();
    }
};

// Releases a WriteGate when it goes out of scope, so a failed check never leaves the writer held.
class ReleaseOnExit
{
    WriteGate& gate_;

public:
    explicit ReleaseOnExit(WriteGate& gate) : gate_(gate)
    {
    }

    ReleaseOnExit(ReleaseOnExit const&) = delete;
    ReleaseOnExit&
    operator=(ReleaseOnExit const&) = delete;

    ~ReleaseOnExit()
    {
        gate_.release();
    }
};

// A backend in memory whose writes block until its WriteGate is released.
class SlowBackend : public Backend
{
    WriteGate& gate_;
    bool open_ = false;

    void
    write(Batch const& batch)
    {
        std::unique_lock lock(gate_.m);
        ++gate_.entered;
        gate_.cv.notify_all();
        if (gate_.throws)
            throw std::runtime_error("slow backend write failed");
        gate_.cv.wait(lock, [&] { return gate_.released; });
        for (auto const& object : batch)
            gate_.objects.emplace(object->getHash(), object);
    }

public:
    explicit SlowBackend(WriteGate& gate) : gate_(gate)
    {
    }

    std::string
    getName() override
    {
        return "slow";
    }

    void
    open(bool) override
    {
        open_ = true;
    }

    bool
    isOpen() override
    {
        return open_;
    }

    void
    close() override
    {
        open_ = false;
    }

    Status
    fetch(uint256 const& hash, std::shared_ptr<NodeObject>* pObject) override
    {
        std::scoped_lock const lock(gate_.m);
        auto const it = gate_.objects.find(hash);
        if (it == gate_.objects.end())
        {
            pObject->reset();
            return Status::NotFound;
        }
        *pObject = it->second;
        return Status::Ok;
    }

    void
    store(std::shared_ptr<NodeObject> const& object) override
    {
        write(Batch{object});
    }

    void
    storeBatch(Batch const& batch) override
    {
        write(batch);
    }

    void
    sync() override
    {
    }

    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)>) override
    {
    }

    int
    getWriteLoad() override
    {
        return 0;
    }

    void
    setDeletePath() override
    {
    }

    [[nodiscard]] int
    fdRequired() const override
    {
        return 0;
    }
};

// Registers SlowBackend as NodeStore type "slow" for its lifetime.
class SlowFactory : public Factory
{
public:
    WriteGate gate;

    SlowFactory()
    {
        Manager::instance().insert(*this);
    }

    SlowFactory(SlowFactory const&) = delete;
    SlowFactory&
    operator=(SlowFactory const&) = delete;

    ~SlowFactory() override
    {
        Manager::instance().erase(*this);
    }

    [[nodiscard]] std::string
    getName() const override
    {
        return "slow";
    }

    std::unique_ptr<Backend>
    createInstance(std::size_t, Section const&, std::size_t, Scheduler&, beast::Journal) override
    {
        return std::make_unique<SlowBackend>(gate);
    }
};

// A database on the "slow" backend with the given [node_db] max_deferred_objects, if any.
std::unique_ptr<Database>
makeSlowDatabase(Scheduler& scheduler, std::string const& maxDeferred, beast::Journal journal)
{
    Section params;
    params.set("type", "slow");
    params.set("path", "slow");
    if (!maxDeferred.empty())
        params.set("max_deferred_objects", maxDeferred);
    return Manager::instance().makeDatabase(megabytes(4), scheduler, 1, params, journal);
}

// Spin until `pred` holds; false once 10 seconds pass without it.
template <class Pred>
bool
spinUntil(Pred const& pred)
{
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!pred())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

// Writes each journal line to stderr, where a death test reads it.
class StderrSink : public beast::Journal::Sink
{
public:
    StderrSink() : Sink(beast::Severity::Fatal, false)
    {
    }

    void
    write(beast::Severity level, std::string const& text) override
    {
        if (level >= threshold())
            writeAlways(level, text);
    }

    void
    writeAlways(beast::Severity, std::string const& text) override
    {
        std::cerr << text << std::endl;
    }
};

}  // namespace

// [node_db] max_deferred_objects defaults to 600,000 and is never below 10,000.
TEST(DeferredWriteLimit, setting_default_and_floor)
{
    SlowFactory const factory;
    DummyScheduler scheduler;
    beast::Journal const journal{TestSink::instance()};
    EXPECT_EQ(makeSlowDatabase(scheduler, "", journal)->maxDeferredObjects(), 600'000u);
    EXPECT_EQ(makeSlowDatabase(scheduler, "0", journal)->maxDeferredObjects(), 10'000u);
    EXPECT_EQ(makeSlowDatabase(scheduler, "9999", journal)->maxDeferredObjects(), 10'000u);
    EXPECT_EQ(makeSlowDatabase(scheduler, "20000", journal)->maxDeferredObjects(), 20'000u);
}

// A malformed or negative [node_db] max_deferred_objects refuses to open the database.
TEST(DeferredWriteLimit, malformed_setting_throws)
{
    SlowFactory const factory;
    DummyScheduler scheduler;
    beast::Journal const journal{TestSink::instance()};
    for (std::string const value : {"-1", "abc", "10k", "1.5"})
    {
        EXPECT_THROW((void)makeSlowDatabase(scheduler, value, journal), std::runtime_error)
            << value;
    }
}

// With deferredCount() above the limit, the build's wait blocks until the writer drains a batch,
// so deferredCount() stays within the limit plus one batch; releasing the backend ends the wait.
TEST(DeferredWriteLimit, wait_blocks_until_writer_drains)
{
    SlowFactory factory;
    DummyScheduler scheduler;
    std::size_t const limit = 10'000;
    auto db =
        makeSlowDatabase(scheduler, std::to_string(limit), beast::Journal{TestSink::instance()});
    ReleaseOnExit const releaseOnExit{factory.gate};

    std::size_t const batchSize = 6'000;
    auto const first = createPredictableBatch(batchSize, kSeedValue + 20);
    auto const second = createPredictableBatch(batchSize, kSeedValue + 21);
    auto const third = createPredictableBatch(batchSize, kSeedValue + 22);

    // At or below the limit the wait returns at once.
    EXPECT_EQ(db->waitDeferredBelowLimit(), std::chrono::microseconds{0});
    db->storeDeferred(Batch{first}, 7);
    ASSERT_TRUE(factory.gate.waitEntered(1));
    EXPECT_EQ(db->waitDeferredBelowLimit(), std::chrono::microseconds{0});
    db->storeDeferred(Batch{second}, 8);
    EXPECT_EQ(db->deferredCount(), 2 * batchSize);
    EXPECT_EQ(db->deferredWaits(), 0u);

    // A build of the third ledger: wait below the limit, then defer.
    std::size_t storedAtReturn = 0;
    std::size_t countAfterDefer = 0;
    std::thread builder([&] {
        (void)db->waitDeferredBelowLimit();
        storedAtReturn = db->getStoreCount();
        db->storeDeferred(Batch{third}, 9);
        countAfterDefer = db->deferredCount();
    });

    // The builder waits while the backend holds the first batch.
    EXPECT_TRUE(spinUntil([&] { return db->deferredWaits() == 1; }));
    EXPECT_EQ(db->getStoreCount(), 0u);
    EXPECT_LE(db->deferredCount(), limit + batchSize);

    factory.gate.release();
    builder.join();
    EXPECT_GE(storedAtReturn, first.size());
    EXPECT_LE(countAfterDefer, limit + batchSize);
    EXPECT_EQ(db->deferredWaits(), 1u);

    db->waitDeferredWrites();
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(db->getStoreCount(), first.size() + second.size() + third.size());
}

// A backend write that throws on the writer thread logs the batch's ledger and ends the process.
TEST(DeferredWriteDeathTest, writer_exception_logs_ledger)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            SlowFactory factory;
            factory.gate.throws = true;
            DummyScheduler scheduler;
            StderrSink sink;
            auto db = makeSlowDatabase(scheduler, "", beast::Journal{sink});
            db->storeDeferred(createPredictableBatch(kNumObjects, kSeedValue + 23), 7);
            db->waitDeferredWrites();
        },
        "deferred write of ledger 7 failed");
}

// The writer hands each deferred batch to the backend's storeBatch() in parts of at most
// kBatchWriteLimitSize objects, never object by object.
TEST(DeferredWriteBatches, writer_uses_backend_batches)
{
    CountingFactory factory;
    DummyScheduler scheduler;
    Section params;
    params.set("type", "counting");
    params.set("path", "counting");
    auto db = Manager::instance().makeDatabase(
        megabytes(4), scheduler, 1, params, beast::Journal{TestSink::instance()});

    auto const small = createPredictableBatch(kNumObjects, kSeedValue + 10);
    auto const large = createPredictableBatch(kBatchWriteLimitSize + 100, kSeedValue + 11);
    db->storeDeferred(Batch{small}, 7);
    db->storeDeferred(Batch{large}, 8);
    db->waitDeferredWrites();

    std::scoped_lock const lock(factory.counts.m);
    EXPECT_EQ(factory.counts.singles, 0u);
    EXPECT_EQ(factory.counts.batches, 3u);
    EXPECT_EQ(factory.counts.largestBatch, static_cast<std::size_t>(kBatchWriteLimitSize));
    EXPECT_EQ(factory.counts.objects.size(), small.size() + large.size());
    EXPECT_EQ(db->getStoreCount(), small.size() + large.size());
}

class DeferredWriteTest : public ::testing::TestWithParam<std::string>
{
protected:
    std::unique_ptr<Database>
    makeDatabase(bool cache)
    {
        Section params;
        params.set("type", GetParam());
        params.set("path", nodeDb_.path());
        if (cache)
        {
            params.set("cache_size", "4096");
            params.set("cache_age", "5");
        }
        return Manager::instance().makeDatabase(megabytes(4), scheduler_, 2, params, journal_);
    }

    static Batch
    makeBatch(std::uint64_t seed)
    {
        beast::XorShiftEngine rng(seed);
        return createPredictableBatch(kNumObjects, rng());
    }

    DummyScheduler scheduler_;
    TempDir const nodeDb_;
    beast::Journal const journal_{TestSink::instance()};
};

// Deferred objects are fetchable at once and stay fetchable once the writer has written them.
TEST_P(DeferredWriteTest, fetchable_before_and_after_write)
{
    auto db = makeDatabase(false);
    auto const batch = makeBatch(kSeedValue);

    db->storeDeferred(Batch{batch}, 7);
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());

    db->waitDeferredWrites();
    EXPECT_EQ(db->getStoreCount(), batch.size());
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());
}

// A miss cached before the object was deferred does not hide it.
TEST_P(DeferredWriteTest, negative_cache_entry_does_not_hide_deferred)
{
    auto db = makeDatabase(true);
    auto const batch = makeBatch(kSeedValue + 1);

    fetchMissing(*db, batch);
    EXPECT_EQ(asyncFound(*db, batch), 0u);

    db->storeDeferred(Batch{batch}, 7);
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());

    db->waitDeferredWrites();
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());
}

// Objects stay fetchable while the writer writes them.
TEST_P(DeferredWriteTest, fetchable_during_write)
{
    auto db = makeDatabase(false);
    auto const batch = makeBatch(kSeedValue + 2);
    db->storeDeferred(Batch{batch}, 7);

    std::atomic<bool> writing{true};
    std::atomic<std::size_t> misses{0};
    std::thread reader([&] {
        do
        {
            for (auto const& obj : batch)
            {
                if (!db->fetchNodeObject(obj->getHash(), 7))
                    ++misses;
            }
        } while (writing.load());
    });
    db->waitDeferredWrites();
    writing = false;
    reader.join();
    EXPECT_EQ(misses.load(), 0u);
    EXPECT_EQ(db->deferredCount(), 0u);
}

// Batches are written in the order deferred, each reported once on the writer thread, and an
// object deferred twice is written once per deferral without losing either.
TEST_P(DeferredWriteTest, several_batches)
{
    auto db = makeDatabase(false);
    auto const first = makeBatch(kSeedValue + 3);
    auto const second = makeBatch(kSeedValue + 4);
    std::mutex m;
    std::vector<std::pair<std::uint32_t, std::size_t>> written;
    std::vector<std::string> threads;
    auto record = [&](std::uint32_t seq) {
        return [&, seq](std::size_t objects, std::chrono::microseconds) {
            std::scoped_lock const lock(m);
            written.emplace_back(seq, objects);
            threads.push_back(beast::getCurrentThreadName());
        };
    };
    db->storeDeferred(Batch{first}, 7, record(7));
    db->storeDeferred(Batch{second}, 8, record(8));
    db->storeDeferred(Batch(first.begin(), first.begin() + 10), 9, record(9));

    db->waitDeferredWrites();
    using Written = std::vector<std::pair<std::uint32_t, std::size_t>>;
    EXPECT_EQ(written, (Written{{7, first.size()}, {8, second.size()}, {9, 10}}));
    EXPECT_EQ(threads, std::vector<std::string>(3, "db writer"));
    EXPECT_EQ(db->getStoreCount(), first.size() + second.size() + 10);
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(fetchCopyOfBatch(*db, first), first);
    EXPECT_EQ(fetchCopyOfBatch(*db, second), second);
}

// With nothing pending, afterDeferredWrites runs its function at once on the caller.
TEST_P(DeferredWriteTest, after_writes_runs_at_once_when_idle)
{
    auto db = makeDatabase(false);
    bool ran = false;
    db->afterDeferredWrites([&] { ran = true; });
    EXPECT_TRUE(ran);

    db->storeDeferred(makeBatch(kSeedValue + 5), 7);
    db->waitDeferredWrites();
    ran = false;
    db->afterDeferredWrites([&] { ran = true; });
    EXPECT_TRUE(ran);
}

// afterDeferredWrites waits for the batches deferred before it and runs on the writer thread.
TEST_P(DeferredWriteTest, after_writes_waits_for_earlier_batches)
{
    auto db = makeDatabase(false);
    auto const batch = makeBatch(kSeedValue + 6);

    // The batch's report holds the writer until released.
    std::mutex m;
    std::condition_variable cv;
    bool release = false;
    db->storeDeferred(Batch{batch}, 7, [&](std::size_t, std::chrono::microseconds) {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return release; });
    });

    std::atomic<bool> ran{false};
    std::string thread;
    std::size_t storedWhenRun = 0;
    db->afterDeferredWrites([&] {
        thread = beast::getCurrentThreadName();
        storedWhenRun = db->getStoreCount();
        ran = true;
    });
    EXPECT_FALSE(ran.load());

    {
        std::scoped_lock const lock(m);
        release = true;
        cv.notify_all();
    }
    db->waitDeferredWrites();
    EXPECT_TRUE(ran.load());
    EXPECT_EQ(thread, "db writer");
    EXPECT_EQ(storedWhenRun, batch.size());
}

// Stopping the database writes every batch still queued.
TEST_P(DeferredWriteTest, stop_writes_queued_batches)
{
    auto db = makeDatabase(false);
    auto const first = makeBatch(kSeedValue + 7);
    auto const second = makeBatch(kSeedValue + 8);
    std::atomic<std::size_t> reported{0};
    auto report = [&](std::size_t objects, std::chrono::microseconds) { reported += objects; };
    db->storeDeferred(Batch{first}, 7, report);
    db->storeDeferred(Batch{second}, 8, report);

    db->stop();
    EXPECT_EQ(reported.load(), first.size() + second.size());
    EXPECT_EQ(db->getStoreCount(), first.size() + second.size());
    EXPECT_EQ(db->deferredCount(), 0u);

    // After the stop, a batch is written on the caller.
    auto const third = makeBatch(kSeedValue + 9);
    db->storeDeferred(Batch{third}, 9, report);
    EXPECT_EQ(reported.load(), first.size() + second.size() + third.size());
}

INSTANTIATE_TEST_SUITE_P(
    DeferredBackends,
    DeferredWriteTest,
    ::testing::ValuesIn(deferredBackends()),
    [](::testing::TestParamInfo<std::string> const& info) { return info.param; });

}  // namespace xrpl::node_store
