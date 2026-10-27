#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>
#include <nodestore/TestBase.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

namespace xrpl::node_store {

namespace {

constexpr std::size_t kShards = 4;

Section
makeParams(std::string const& path, std::size_t shards)
{
    Section params;
    params.set("type", "nudb");
    params.set("path", path);
    if (shards != 0)
        params.set("shards", std::to_string(shards));
    return params;
}

}  // namespace

class ShardedBackendTest : public ::testing::Test
{
protected:
    std::unique_ptr<Backend>
    makeBackend(std::string const& path, std::size_t shards)
    {
        return Manager::instance().makeBackend(
            makeParams(path, shards), megabytes(4), scheduler_, journal_);
    }

    [[nodiscard]] std::string
    shardDir(std::size_t index) const
    {
        return (std::filesystem::path(dir_.path()) / ("shard-" + std::to_string(index))).string();
    }

    DummyScheduler scheduler_;
    TempDir const dir_;
    beast::Journal const journal_{TestSink::instance()};
};

// Each object lands in the shard its key's last byte names, and the store reads them all back
// after a reopen.
TEST_F(ShardedBackendTest, objects_land_in_their_shard)
{
    auto const batch = createPredictableBatch(kNumObjects, kSeedValue);
    {
        auto backend = makeBackend(dir_.path(), kShards);
        backend->open();
        backend->storeBatch(batch);
        backend->store(createPredictableBatch(1, kSeedValue + 1).front());
        backend->close();
    }

    for (std::size_t i = 0; i < kShards; ++i)
    {
        ASSERT_TRUE(std::filesystem::exists(std::filesystem::path(shardDir(i)) / "nudb.dat"));
        auto shard = makeBackend(shardDir(i), 0);
        shard->open(false);
        for (auto const& obj : batch)
        {
            std::shared_ptr<NodeObject> found;
            auto const status = shard->fetch(obj->getHash(), &found);
            bool const here = (*(obj->getHash().end() - 1) % kShards) == i;
            EXPECT_EQ(status, here ? Status::Ok : Status::NotFound);
        }
        shard->close();
    }

    auto backend = makeBackend(dir_.path(), kShards);
    backend->open(false);
    EXPECT_EQ(fetchCopyOfBatch(*backend, batch), batch);
    backend->close();
}

// A store opened with another shard count than it was written with is refused, either way.
TEST_F(ShardedBackendTest, shard_count_must_match_the_store)
{
    {
        auto backend = makeBackend(dir_.path(), kShards);
        backend->open();
        backend->close();
    }
    EXPECT_THROW((void)makeBackend(dir_.path(), 0), std::runtime_error);
    EXPECT_THROW((void)makeBackend(dir_.path(), 2), std::runtime_error);

    TempDir const plain;
    {
        auto backend = makeBackend(plain.path(), 0);
        backend->open();
        backend->close();
    }
    EXPECT_THROW((void)makeBackend(plain.path(), kShards), std::runtime_error);
}

// A rotated-out sharded store removes its whole directory on close.
TEST_F(ShardedBackendTest, delete_path_removes_every_shard)
{
    auto const path = (std::filesystem::path(dir_.path()) / "rotated").string();
    auto backend = makeBackend(path, kShards);
    backend->open();
    backend->storeBatch(createPredictableBatch(100, kSeedValue + 2));
    backend->setDeletePath();
    backend->close();
    EXPECT_FALSE(std::filesystem::exists(path));
}

// Deferred writes reach a sharded store and are read back from it.
TEST_F(ShardedBackendTest, deferred_writes_reach_every_shard)
{
    auto const batch = createPredictableBatch(kNumObjects, kSeedValue + 3);
    auto db = Manager::instance().makeDatabase(
        megabytes(4), scheduler_, 1, makeParams(dir_.path(), kShards), journal_);
    db->storeDeferred(Batch{batch}, 7);
    db->waitDeferredWrites();
    EXPECT_EQ(db->getStoreCount(), batch.size());
    EXPECT_EQ(db->deferredCount(), 0u);
    EXPECT_EQ(fetchCopyOfBatch(*db, batch), batch);
}

}  // namespace xrpl::node_store
