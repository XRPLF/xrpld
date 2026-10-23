#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>
#include <nodestore/TestBase.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

}  // namespace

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

// Deferred objects are fetchable at once and reach the backend only on writeDeferred.
TEST_P(DeferredWriteTest, fetchable_before_and_after_write)
{
    auto db = makeDatabase(false);
    auto const batch = makeBatch(kSeedValue);

    db->storeDeferred(Batch{batch}, 7);
    EXPECT_EQ(db->getStoreCount(), 0u);
    EXPECT_EQ(db->deferredCount(), batch.size());
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());

    EXPECT_EQ(db->writeDeferred(), batch.size());
    EXPECT_EQ(db->getStoreCount(), batch.size());
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());

    // Nothing left to write.
    EXPECT_EQ(db->writeDeferred(), 0u);
    EXPECT_EQ(db->getStoreCount(), batch.size());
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

    db->writeDeferred();
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
    EXPECT_EQ(asyncFound(*db, batch), batch.size());
}

// Objects stay fetchable while another thread writes them.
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
    db->writeDeferred();
    writing = false;
    reader.join();
    EXPECT_EQ(misses.load(), 0u);
    EXPECT_EQ(db->deferredCount(), 0u);
}

// Batches deferred separately are all written, and an object deferred twice is written once
// per deferral without losing either.
TEST_P(DeferredWriteTest, several_batches)
{
    auto db = makeDatabase(false);
    auto const first = makeBatch(kSeedValue + 3);
    auto const second = makeBatch(kSeedValue + 4);
    db->storeDeferred(Batch{first}, 7);
    db->storeDeferred(Batch{second}, 8);
    db->storeDeferred(Batch(first.begin(), first.begin() + 10), 9);
    EXPECT_EQ(db->deferredCount(), first.size() + second.size());

    EXPECT_EQ(db->writeDeferred(), first.size() + second.size() + 10);
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(fetchCopyOfBatch(*db, first), first);
    EXPECT_EQ(fetchCopyOfBatch(*db, second), second);
}

INSTANTIATE_TEST_SUITE_P(
    DeferredBackends,
    DeferredWriteTest,
    ::testing::ValuesIn(deferredBackends()),
    [](::testing::TestParamInfo<std::string> const& info) { return info.param; });

}  // namespace xrpl::node_store
