#include <xrpl/nodestore/DatabaseRotating.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/rngfill.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/nodestore/detail/DatabaseRotatingImp.h>
#include <xrpl/nodestore/detail/KeyFilter.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace xrpl::node_store {

namespace {

// Objects with random keys and small payloads, so a batch can span several backend writes.
Batch
makeObjects(std::size_t count, std::uint64_t seed)
{
    beast::XorShiftEngine rng(seed);
    Batch batch;
    batch.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        uint256 key;
        beast::rngfill(key.begin(), key.size(), rng);
        Blob data(32);
        beast::rngfill(data.data(), data.size(), rng);
        batch.push_back(
            NodeObject::createObject(NodeObjectType::AccountNode, std::move(data), key));
    }
    return batch;
}

void
storeEach(Database& db, Batch const& batch)
{
    for (auto const& obj : batch)
        db.store(obj->getType(), Blob(obj->getData()), obj->getHash(), 0);
}

void
noop(std::string const&, std::string const&)
{
}

}  // namespace

class DatabaseRotatingTest : public ::testing::Test
{
protected:
    // A Memory backend under a name no other backend in this process uses.
    std::unique_ptr<Backend>
    makeBackend()
    {
        static std::size_t next = 0;
        Section params;
        params.set(Keys::kType, "memory");
        params.set(Keys::kPath, "rotating-test-" + std::to_string(next++));
        auto backend = Manager::instance().makeBackend(params, megabytes(4), scheduler_, journal_);
        backend->open();
        return backend;
    }

    std::unique_ptr<DatabaseRotating>
    makeDatabase(char const* rotationFilter)
    {
        Section config;
        config.set(Keys::kRotationFilter, rotationFilter);
        return std::make_unique<DatabaseRotatingImp>(
            scheduler_, 1, makeBackend(), makeBackend(), config, journal_);
    }

    DummyScheduler scheduler_;
    beast::Journal const journal_{TestSink::instance()};
};

TEST_F(DatabaseRotatingTest, archive_filter_holds_every_key_stored_since_it_became_writable)
{
    auto const db = makeDatabase("1");
    EXPECT_EQ(db->archiveFilter(), nullptr);

    // Stored before the first rotation, then served by the archive.
    auto const archived = makeObjects(10, 1);
    storeEach(*db, archived);

    db->rotate(makeBackend(), noop);
    EXPECT_EQ(db->archiveFilter(), nullptr);

    auto const stored = makeObjects(100, 2);
    storeEach(*db, stored);

    // More than one backend write, so storeBatch writes it in parts.
    auto const batched = makeObjects(kBatchWriteLimitSize + 100, 3);
    db->storeDeferred(Batch(batched), 0);
    db->waitDeferredWrites();

    auto const copied =
        db->fetchNodeObject(archived[0]->getHash(), 0, FetchType::Synchronous, true);
    ASSERT_NE(copied, nullptr);

    db->rotate(makeBackend(), noop);
    auto const filter = db->archiveFilter();
    ASSERT_NE(filter, nullptr);

    std::size_t missing = 0;
    for (auto const& obj : stored)
        missing += filter->mayContain(obj->getHash()) ? 0 : 1;
    for (auto const& obj : batched)
        missing += filter->mayContain(obj->getHash()) ? 0 : 1;
    EXPECT_EQ(missing, 0u);
    EXPECT_TRUE(filter->mayContain(archived[0]->getHash()));
}

TEST_F(DatabaseRotatingTest, archive_filter_is_absent_when_off)
{
    auto const db = makeDatabase("0");
    for (std::uint64_t rotation = 1; rotation <= 3; ++rotation)
    {
        storeEach(*db, makeObjects(10, rotation + 10));
        db->rotate(makeBackend(), noop);
        EXPECT_EQ(db->archiveFilter(), nullptr);
    }
}

TEST_F(DatabaseRotatingTest, import_leaves_the_next_archive_without_a_filter)
{
    auto const db = makeDatabase("1");
    db->rotate(makeBackend(), noop);

    auto const source = makeDatabase("0");
    storeEach(*source, makeObjects(10, 4));
    db->importDatabase(*source);
    storeEach(*db, makeObjects(10, 5));

    db->rotate(makeBackend(), noop);
    EXPECT_EQ(db->archiveFilter(), nullptr);
}

TEST_F(DatabaseRotatingTest, copied_forward_counts_duplicate_and_ordinary_copies)
{
    auto const db = makeDatabase("0");
    auto const objects = makeObjects(2, 6);
    storeEach(*db, objects);
    db->rotate(makeBackend(), noop);
    EXPECT_EQ(db->copiedForward(), 0u);

    db->setRotationInFlight(true);
    EXPECT_NE(db->fetchNodeObject(objects[0]->getHash(), 0, FetchType::Synchronous, true), nullptr);
    EXPECT_NE(
        db->fetchNodeObject(objects[1]->getHash(), 0, FetchType::Synchronous, false), nullptr);
    db->setRotationInFlight(false);

    EXPECT_EQ(db->copiedForward(), 2u);
}

}  // namespace xrpl::node_store
