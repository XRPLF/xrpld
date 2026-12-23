#include <xrpl/nodestore/Database.h>

#include <tests/libxrpl/helpers/TestSink.h>
#include <tests/libxrpl/helpers/ThrowingNodeStore.h>
#include <tests/libxrpl/nodestore/TestBase.h>

#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/basics/Mutex.hpp>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/scope.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/nodestore/detail/DatabaseRotatingImp.h>
#include <xrpl/protocol/SystemParameters.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <format>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace xrpl::node_store {

namespace {

std::vector<std::string>
allBackends()
{
#if XRPL_ROCKSDB_AVAILABLE
    return {"memory", "nudb", "rocksdb"};
#else
    return {"memory", "nudb"};
#endif
}

std::vector<std::string>
persistentBackends()
{
    std::vector<std::string> types{"nudb"};
#if XRPL_ROCKSDB_AVAILABLE
    types.emplace_back("rocksdb");
#endif
    return types;
}

std::vector<std::string>
importBackends()
{
    std::vector<std::string> types{"nudb"};
#if XRPL_ROCKSDB_AVAILABLE
    types.emplace_back("rocksdb");
#endif
#ifdef XRPL_ENABLE_SQLITE_BACKEND_TESTS
    types.emplace_back("sqlite");
#endif
    return types;
}

}  // namespace

// Shared setup for the parameterized Database tests: builds the node params,
// journal and a predictable batch per test, mirroring Backend.cpp's fixture.
struct NodeStoreDatabaseTestBase : public ::testing::TestWithParam<std::string>
{
public:
    NodeStoreDatabaseTestBase()
    {
        nodeParams.set("type", GetParam());
        nodeParams.set("path", nodeDb.path());

        beast::XorShiftEngine rng(kSeedValue);
        batch = createPredictableBatch(kNumObjects, rng());
    }

    std::unique_ptr<Database>
    makeDatabase()
    {
        return Manager::instance().makeDatabase(megabytes(4), scheduler, 2, nodeParams, journal);
    }

    DummyScheduler scheduler;
    TempDir const nodeDb;
    beast::Journal const journal{TestSink::instance()};
    Section nodeParams;
    Batch batch;
};

struct NodeStoreDatabaseTest : public NodeStoreDatabaseTestBase
{
};

struct NodeStoreDatabasePersistenceTest : public NodeStoreDatabaseTestBase
{
};

TEST_P(NodeStoreDatabaseTest, store_and_fetch)
{
    auto db = makeDatabase();

    storeBatch(*db, batch);

    {
        SCOPED_TRACE("read in original order");
        auto const copy = fetchCopyOfBatch(*db, batch);
        EXPECT_EQ(batch, copy);
    }

    {
        SCOPED_TRACE("read in shuffled order");
        beast::XorShiftEngine rng(kSeedValue);
        std::shuffle(batch.begin(), batch.end(), rng);
        auto const copy = fetchCopyOfBatch(*db, batch);
        EXPECT_EQ(batch, copy);
    }
}

TEST_P(NodeStoreDatabasePersistenceTest, round_trip)
{
    {
        auto db = makeDatabase();
        storeBatch(*db, batch);
    }

    // re-open without the ephemeral db
    auto db = makeDatabase();

    auto copy = fetchCopyOfBatch(*db, batch);
    std::ranges::sort(batch, LessThan{});
    std::ranges::sort(copy, LessThan{});
    EXPECT_EQ(batch, copy);
}

// missing-key path at the Database layer. Mirrors Backend's fetch_missing —
// fetching keys that were never stored must return nullptr (NotFound).
TEST_P(NodeStoreDatabaseTest, fetch_missing)
{
    auto db = makeDatabase();

    // never store: every key must be absent
    fetchMissing(*db, batch);
}

INSTANTIATE_TEST_SUITE_P(
    NodeStoreBackends,
    NodeStoreDatabaseTest,
    ::testing::ValuesIn(allBackends()),
    [](::testing::TestParamInfo<std::string> const& info) { return info.param; });

INSTANTIATE_TEST_SUITE_P(
    PersistentBackends,
    NodeStoreDatabasePersistenceTest,
    ::testing::ValuesIn(persistentBackends()),
    [](::testing::TestParamInfo<std::string> const& info) { return info.param; });

TEST(NodeStoreDatabase, memory_earliest_seq)
{
    DummyScheduler scheduler;
    TempDir const nodeDb;
    Section nodeParams;
    nodeParams.set("type", "memory");
    nodeParams.set("path", nodeDb.path());

    beast::Journal const journal(TestSink::instance());

    // default earliest ledger sequence
    {
        auto db = Manager::instance().makeDatabase(megabytes(4), scheduler, 2, nodeParams, journal);
        EXPECT_EQ(db->earliestLedgerSeq(), kXrpLedgerEarliestSeq);
    }

    // invalid earliest_seq value
    {
        nodeParams.set("earliest_seq", "0");
        try
        {
            auto const db =
                Manager::instance().makeDatabase(megabytes(4), scheduler, 2, nodeParams, journal);
            FAIL() << "expected runtime_error for earliest_seq=0";
        }
        catch (std::runtime_error const& e)
        {
            EXPECT_STREQ(e.what(), "Invalid earliest_seq");
        }
    }

    // valid earliest_seq value
    {
        nodeParams.set("earliest_seq", "1");
        auto db = Manager::instance().makeDatabase(megabytes(4), scheduler, 2, nodeParams, journal);
        EXPECT_EQ(db->earliestLedgerSeq(), 1u);
    }
}

namespace {

using Failure = test::ThrowingBackendFactory::Failure;

/**
 * @brief A signal that one thread sets and that another thread waits for.
 */
class Signal
{
    static constexpr std::chrono::seconds kHangGuard{10};

    Mutex<bool> set_;
    std::condition_variable changed_;

public:
    /**
     * @brief Set the signal and wake each thread that waits for it.
     */
    void
    set()
    {
        *set_.lock() = true;
        changed_.notify_all();
    }

    /**
     * @brief Wait for the signal.
     *
     * @return Whether the signal was set. The wait has a time limit, so that a signal that never
     *         comes fails the test and does not hang it.
     */
    [[nodiscard]] bool
    wait()
    {
        auto lock = set_.lock<std::unique_lock>();
        return changed_.wait_for(lock, kHangGuard, [&lock] { return *lock; });
    }
};

/**
 * @brief Whether a fetch must throw.
 */
enum class ExpectThrow : bool { No = false, Yes };

/**
 * @brief Read one record.
 *
 * @param db The database to read.
 * @param key The key of the record.
 * @return Whether the read threw.
 */
bool
readThrows(Database& db, UInt256 const& key)
{
    try
    {
        db.fetchNodeObject(key);
    }
    catch (std::exception const&)
    {
        return true;
    }
    return false;
}

// A status that shows an I/O error, as RocksDB returns it.
constexpr auto kIoError = static_cast<Status>(static_cast<int>(Status::CustomCode) + 5);

// The number of keys of a read health test. It is above the limit, so that a test can read
// records that did not fail before.
constexpr std::size_t kHealthKeyCount = 4 * Database::kMaxFailedReadKeys;

}  // namespace

/**
 * @brief Shared setup for the tests of the read health: a database over a backend whose reads
 * can fail.
 */
struct NodeStoreReadHealthTest : public ::testing::Test
{
    /**
     * @brief Create the keys and the database.
     */
    NodeStoreReadHealthTest()
    {
        nodeParams.set("type", factory.getName());
        nodeParams.set("path", "read_health");
        beast::XorShiftEngine rng(kSeedValue);
        // The records are never stored, so every read reaches the backend.
        keys = createPredictableBatch(kHealthKeyCount, rng());
        db = Manager::instance().makeDatabase(megabytes(4), scheduler, 1, nodeParams, journal);
    }

    /**
     * @brief Make the reads of different records throw, and then make the reads work again.
     *
     * @param first The index of the first record.
     * @param count The number of records.
     */
    void
    failReads(std::size_t first, std::size_t count)
    {
        factory.arm(Failure::StdException);
        ScopeExit const disarm{[this] { factory.arm(Failure::None); }};
        for (auto i = first; i < first + count; ++i)
            EXPECT_TRUE(readThrows(*db, keys[i]->getHash()));
    }

    test::ThrowingBackendFactory factory;
    DummyScheduler scheduler;
    beast::Journal const journal{TestSink::instance()};
    Section nodeParams;
    Batch keys;
    std::unique_ptr<Database> db;
};

TEST_F(NodeStoreReadHealthTest, healthy_at_start)
{
    EXPECT_TRUE(db->areReadsHealthy());
}

// Reads of different records that throw, with no read that works in between, make the reads
// unhealthy exactly at the limit.
TEST_F(NodeStoreReadHealthTest, unhealthy_after_failures_of_different_records)
{
    failReads(0, Database::kMaxFailedReadKeys - 1);
    EXPECT_TRUE(db->areReadsHealthy());

    factory.arm(Failure::StdException);
    EXPECT_TRUE(readThrows(*db, keys[Database::kMaxFailedReadKeys - 1]->getHash()));
    EXPECT_FALSE(db->areReadsHealthy());
}

// A read that returns, even for a record that is not there, resets the count.
TEST_F(NodeStoreReadHealthTest, a_read_that_returns_resets_the_count)
{
    failReads(0, Database::kMaxFailedReadKeys - 1);

    EXPECT_FALSE(readThrows(*db, keys[Database::kMaxFailedReadKeys]->getHash()));
    EXPECT_TRUE(db->areReadsHealthy());

    // The count starts again: other records can fail up to the same limit. Without the reset,
    // the first of them makes the reads unhealthy.
    failReads(Database::kMaxFailedReadKeys + 1, Database::kMaxFailedReadKeys - 1);
    EXPECT_TRUE(db->areReadsHealthy());
}

// One bad record fails on every read. However often it is read, it counts once, so a peer that
// asks for it cannot make the reads unhealthy.
TEST_F(NodeStoreReadHealthTest, one_bad_record_never_makes_the_reads_unhealthy)
{
    // Many more reads than the limit of failed records.
    static constexpr std::size_t kReads = 10 * Database::kMaxFailedReadKeys;

    auto const bad = keys[0]->getHash();
    factory.markBad(bad);

    for (auto i = 0uz; i < kReads; ++i)
        EXPECT_TRUE(readThrows(*db, bad));

    EXPECT_TRUE(db->areReadsHealthy());
}

// Reads of different records that return an I/O status, as RocksDB does, make the reads
// unhealthy without an exception.
TEST_F(NodeStoreReadHealthTest, io_status_of_different_records_makes_the_reads_unhealthy)
{
    factory.armStatus(kIoError);
    for (auto i = 0uz; i < Database::kMaxFailedReadKeys - 1; ++i)
        EXPECT_FALSE(readThrows(*db, keys[i]->getHash()));
    EXPECT_TRUE(db->areReadsHealthy());

    EXPECT_FALSE(readThrows(*db, keys[Database::kMaxFailedReadKeys - 1]->getHash()));
    EXPECT_FALSE(db->areReadsHealthy());

    factory.arm(Failure::None);
    EXPECT_FALSE(readThrows(*db, keys[Database::kMaxFailedReadKeys]->getHash()));
    EXPECT_TRUE(db->areReadsHealthy());
}

// The same holds for the backend error status.
TEST_F(NodeStoreReadHealthTest, backend_error_status_makes_the_reads_unhealthy)
{
    factory.armStatus(Status::BackendError);
    for (auto i = 0uz; i < Database::kMaxFailedReadKeys; ++i)
        EXPECT_FALSE(readThrows(*db, keys[i]->getHash()));
    EXPECT_FALSE(db->areReadsHealthy());
}

// A record that does not decode (DataCorrupt) is not an error of the store, and a peer can ask for
// it as often as it likes, so any number of such reads leave the reads healthy.
TEST_F(NodeStoreReadHealthTest, data_corrupt_status_never_makes_the_reads_unhealthy)
{
    factory.armStatus(Status::DataCorrupt);
    for (auto const& key : keys)
        EXPECT_FALSE(readThrows(*db, key->getHash()));
    EXPECT_TRUE(db->areReadsHealthy());
}

// Bad records are below the limit while the store still reads other records.
TEST_F(NodeStoreReadHealthTest, bad_records_among_good_reads_stay_healthy)
{
    // Each round reads every bad record, and then one good record.
    static constexpr std::size_t kRounds = 3;

    for (auto i = 0uz; i < Database::kMaxFailedReadKeys; ++i)
        factory.markBad(keys[i]->getHash());

    for (auto round = 0uz; round < kRounds; ++round)
    {
        for (auto i = 0uz; i < Database::kMaxFailedReadKeys; ++i)
            EXPECT_TRUE(readThrows(*db, keys[i]->getHash()));
        EXPECT_FALSE(readThrows(*db, keys[Database::kMaxFailedReadKeys + round]->getHash()));
    }

    EXPECT_TRUE(db->areReadsHealthy());
}

/**
 * @brief Shared setup for the tests of the read health of a rotating store: a database over two
 * backends, of which the test chooses the one whose reads fail.
 */
struct NodeStoreRotatingReadHealthTest : public ::testing::Test
{
    /**
     * @brief Create the keys. The test creates the database with makeDatabase().
     */
    NodeStoreRotatingReadHealthTest()
    {
        beast::XorShiftEngine rng(kSeedValue);
        keys = createPredictableBatch(kHealthKeyCount, rng());
    }

    /**
     * @brief Create an open backend.
     *
     * The path holds the name of the test, because the memory backends of one path share their
     * records.
     *
     * @param type The type of the backend.
     * @param role The role of the backend in the database, which makes the path unique.
     * @return The backend.
     */
    std::unique_ptr<Backend>
    makeBackend(std::string const& type, std::string const& role)
    {
        Section params;
        params.set("type", type);
        params.set(
            "path",
            std::format(
                "rotating_read_health_{}_{}",
                ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                role));
        auto backend = Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
        backend->open();
        return backend;
    }

    /**
     * @brief Create the rotating database.
     *
     * @param writableType The type of the writable backend.
     * @param archiveType The type of the archive backend.
     */
    void
    makeDatabase(std::string const& writableType, std::string const& archiveType)
    {
        archive = makeBackend(archiveType, "archive");
        db = std::make_unique<DatabaseRotatingImp>(
            scheduler, 1, makeBackend(writableType, "writable"), archive, Section{}, journal);
    }

    /**
     * @brief Fetch different records, and check that each fetch throws or returns.
     *
     * @param first The index of the first record.
     * @param count The number of records.
     * @param expectThrow Whether each fetch must throw.
     */
    void
    fetchRecords(std::size_t first, std::size_t count, ExpectThrow expectThrow)
    {
        for (auto i = first; i < first + count; ++i)
            EXPECT_EQ(readThrows(*db, keys[i]->getHash()), expectThrow == ExpectThrow::Yes);
    }

    /**
     * @brief Fetch different records while a backend fails, and check that the reads become
     * unhealthy exactly at the limit.
     *
     * @param first The index of the first record.
     * @param expectThrow Whether each fetch must throw.
     */
    void
    expectUnhealthyAtLimit(std::size_t first, ExpectThrow expectThrow)
    {
        fetchRecords(first, Database::kMaxFailedReadKeys - 1, expectThrow);
        EXPECT_TRUE(db->areReadsHealthy());

        fetchRecords(first + Database::kMaxFailedReadKeys - 1, 1, expectThrow);
        EXPECT_FALSE(db->areReadsHealthy());
    }

    test::ThrowingBackendFactory factory;
    // The types of the backends of the tests: one that always works and one whose reads can fail.
    std::string const working = "memory";
    std::string const failing = factory.getName();
    DummyScheduler scheduler;
    beast::Journal const journal{TestSink::instance()};
    Batch keys;
    std::shared_ptr<Backend> archive;
    std::unique_ptr<Database> db;
};

namespace {

/**
 * @brief The backend of a rotating store that cannot be read.
 */
enum class FailingBackend { Writable, Archive };

/**
 * @brief One case of a rotating store with one backend that cannot be read.
 */
struct FailingBackendCase
{
    std::string_view name;
    FailingBackend backend;
    // Yes when the backend throws, No when it returns an I/O status.
    ExpectThrow expectThrow;
};

}  // namespace

/**
 * @brief The rotating store setup for the cases that differ only in the backend that fails and in
 * the way it fails.
 */
struct NodeStoreRotatingFailingBackendTest
    : public NodeStoreRotatingReadHealthTest,
      public ::testing::WithParamInterface<FailingBackendCase>
{
};

// The other backend answers "not found" for each record. That answer does not hide that one
// backend cannot be read.
TEST_P(NodeStoreRotatingFailingBackendTest, makes_the_reads_unhealthy)
{
    auto const& [name, backend, expectThrow] = GetParam();

    if (backend == FailingBackend::Archive)
    {
        makeDatabase(working, failing);
    }
    else
    {
        makeDatabase(failing, working);
    }

    if (expectThrow == ExpectThrow::Yes)
    {
        factory.arm(Failure::StdException);
    }
    else
    {
        factory.armStatus(kIoError);
    }

    expectUnhealthyAtLimit(0, expectThrow);
}

INSTANTIATE_TEST_SUITE_P(
    FailingBackends,
    NodeStoreRotatingFailingBackendTest,
    ::testing::Values(
        FailingBackendCase{
            .name = "archive_that_throws",
            .backend = FailingBackend::Archive,
            .expectThrow = ExpectThrow::Yes},
        FailingBackendCase{
            .name = "archive_that_returns_io_status",
            .backend = FailingBackend::Archive,
            .expectThrow = ExpectThrow::No},
        FailingBackendCase{
            .name = "writable_that_returns_io_status",
            .backend = FailingBackend::Writable,
            .expectThrow = ExpectThrow::No}),
    [](::testing::TestParamInfo<FailingBackendCase> const& info) {
        return std::string{info.param.name};
    });

// A writable backend that cannot be read makes the reads unhealthy also while the archive backend
// still holds the records.
TEST_F(NodeStoreRotatingReadHealthTest, record_found_in_archive_does_not_hide_a_failed_writable)
{
    makeDatabase(failing, working);
    storeBatch(*archive, keys);
    factory.armStatus(kIoError);

    EXPECT_NE(db->fetchNodeObject(keys[0]->getHash()), nullptr);
    expectUnhealthyAtLimit(0, ExpectThrow::No);
}

// A fetch that reads both backends without an error resets the count.
TEST_F(NodeStoreRotatingReadHealthTest, a_fetch_without_an_error_resets_the_count)
{
    makeDatabase(working, failing);
    factory.arm(Failure::StdException);
    fetchRecords(0, Database::kMaxFailedReadKeys - 1, ExpectThrow::Yes);

    factory.arm(Failure::None);
    fetchRecords(Database::kMaxFailedReadKeys, 1, ExpectThrow::No);
    EXPECT_TRUE(db->areReadsHealthy());

    // The count starts again: other records can fail up to the same limit. Without the reset,
    // the first of them makes the reads unhealthy.
    factory.arm(Failure::StdException);
    expectUnhealthyAtLimit(Database::kMaxFailedReadKeys + 1, ExpectThrow::Yes);
}

// Every read posted to the database completes exactly once, including reads still queued when
// stop() closes the queue and reads posted after it.
TEST(NodeStoreDatabase, stop_completes_every_read_once)
{
    DummyScheduler scheduler;
    TempDir const nodeDb;
    Section nodeParams;
    nodeParams.set("type", "memory");
    nodeParams.set("path", nodeDb.path());
    beast::Journal const journal(TestSink::instance());

    // One read thread, so a callback that blocks parks the whole queue.
    auto db = Manager::instance().makeDatabase(megabytes(4), scheduler, 1, nodeParams, journal);

    struct Outcome
    {
        std::atomic<int> calls{0};
        std::atomic<bool> null{false};
    };
    Outcome queued;
    Outcome blocked;
    Outcome late;
    Signal entered;
    Signal released;
    Signal queuedDone;

    // ASSERT_TRUE below returns early. Release the parked callback and join the read thread
    // before the locals the callbacks capture go out of scope.
    ScopeExit const finish{[&] {
        released.set();
        db->stop();
    }};

    // The first read parks the read thread inside its callback until the test releases it.
    db->asyncFetch(UInt256{1}, 1, [&](std::shared_ptr<NodeObject> const& object) {
        entered.set();
        EXPECT_TRUE(released.wait());
        // The result is published before the count, so a reader that sees the count sees it.
        blocked.null = !object;
        ++blocked.calls;
    });
    ASSERT_TRUE(entered.wait());

    // With the thread parked, this read stays in the queue.
    db->asyncFetch(UInt256{2}, 1, [&](std::shared_ptr<NodeObject> const& object) {
        queued.null = !object;
        ++queued.calls;
        queuedDone.set();
    });

    // stop() closes the queue and completes the queued read with no object, then waits for the
    // read thread, which is still parked. So it runs on its own thread.
    std::thread stopper{[&] { db->stop(); }};
    EXPECT_TRUE(queuedDone.wait());
    EXPECT_EQ(queued.calls, 1);
    EXPECT_TRUE(queued.null);

    // A read posted after the queue closed completes at once, on the caller's thread.
    db->asyncFetch(UInt256{3}, 1, [&](std::shared_ptr<NodeObject> const& object) {
        late.null = !object;
        ++late.calls;
    });
    EXPECT_EQ(late.calls, 1);
    EXPECT_TRUE(late.null);

    released.set();
    stopper.join();

    // The parked read completed on the read thread, and nothing ran twice.
    EXPECT_EQ(blocked.calls, 1);
    EXPECT_TRUE(blocked.null);
    EXPECT_EQ(queued.calls, 1);
    EXPECT_EQ(late.calls, 1);
}

struct DatabaseImportTest : public ::testing::TestWithParam<std::string>
{
};

TEST_P(DatabaseImportTest, same_backend)
{
    auto const type = GetParam();

    DummyScheduler scheduler;
    beast::Journal const journal(TestSink::instance());

    TempDir const srcDir;
    Section srcParams;
    srcParams.set("type", type);
    srcParams.set("path", srcDir.path());

    auto batch = createPredictableBatch(kNumObjects, kSeedValue);

    // write to source db
    {
        auto src = Manager::instance().makeDatabase(megabytes(4), scheduler, 2, srcParams, journal);
        storeBatch(*src, batch);
    }

    Batch copy;
    {
        // re-open source and import into a fresh destination
        auto src = Manager::instance().makeDatabase(megabytes(4), scheduler, 2, srcParams, journal);

        TempDir const destDir;
        Section destParams;
        destParams.set("type", type);
        destParams.set("path", destDir.path());

        auto dest =
            Manager::instance().makeDatabase(megabytes(4), scheduler, 2, destParams, journal);

        dest->importDatabase(*src);
        copy = fetchCopyOfBatch(*dest, batch);
    }

    std::ranges::sort(batch, LessThan{});
    std::ranges::sort(copy, LessThan{});
    EXPECT_EQ(batch, copy);
}

INSTANTIATE_TEST_SUITE_P(
    ImportBackends,
    DatabaseImportTest,
    ::testing::ValuesIn(importBackends()),
    [](::testing::TestParamInfo<std::string> const& info) { return info.param; });

}  // namespace xrpl::node_store
