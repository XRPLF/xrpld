#include <tests/libxrpl/helpers/CaptureSink.h>
#include <tests/libxrpl/helpers/TestSink.h>
#include <tests/libxrpl/nodestore/TestBase.h>

#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>

#include <gtest/gtest.h>
#include <nudb/error.hpp>
#include <nudb/store.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::node_store {

namespace {

Section
makeSection(std::string const& path, std::string const& blockSize = "")
{
    Section params;
    params.set("type", "nudb");
    params.set("path", path);
    if (!blockSize.empty())
        params.set("nudb_block_size", blockSize);
    return params;
}

void
runRoundTrip(Section const& params, std::size_t expectedBlocksize)
{
    DummyScheduler scheduler;
    beast::Journal const journal(TestSink::instance());
    auto backend = Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);

    ASSERT_TRUE(backend);
    ASSERT_EQ(backend->getBlockSize(), expectedBlocksize);
    backend->open();
    ASSERT_TRUE(backend->isOpen());

    auto const batch = createPredictableBatch(10, 12345);
    storeBatch(*backend, batch);

    auto const copy = fetchCopyOfBatch(*backend, batch);

    backend->close();
    EXPECT_EQ(batch, copy);
}

// Store `value` as it is, without the encoding that the backend applies.
void
insertRaw(
    std::filesystem::path const& folder,
    UInt256 const& key,
    std::vector<std::uint8_t> const& value)
{
    nudb::store db;
    nudb::error_code ec;
    db.open(
        (folder / "nudb.dat").string(),
        (folder / "nudb.key").string(),
        (folder / "nudb.log").string(),
        ec);
    ASSERT_FALSE(ec) << ec.message();
    db.insert(key.data(), value.data(), value.size(), ec);
    ASSERT_FALSE(ec) << ec.message();
    db.close(ec);
    ASSERT_FALSE(ec) << ec.message();
}

}  // namespace

TEST(NuDBFactory, default_block_size)
{
    TempDir const tempDir;
    auto const params = makeSection(tempDir.path());
    ASSERT_NO_FATAL_FAILURE(runRoundTrip(params, 4096));
}

TEST(NuDBFactory, valid_block_sizes)
{
    auto const kValidSizes = std::to_array<std::size_t>({4096, 8192, 16384, 32768});
    for (auto const size : kValidSizes)
    {
        SCOPED_TRACE("size=" + std::to_string(size));
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), std::to_string(size));
        ASSERT_NO_FATAL_FAILURE(runRoundTrip(params, size));
    }

    // empty value is ignored by config parser; default (4096) is used
    {
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), "");
        ASSERT_NO_FATAL_FAILURE(runRoundTrip(params, 4096));
    }
}

TEST(NuDBFactory, invalid_block_sizes)
{
    std::vector<std::string> const kInvalidSizes = {
        "2048",    // too small
        "1024",    // too small
        "65536",   // too large
        "131072",  // too large
        "5000",    // not power of 2
        "6000",    // not power of 2
        "10000",   // not power of 2
        "0",       // zero
        "-1",      // negative
        "abc",     // non-numeric
        "4k",      // invalid format
        "4096.5",  // decimal
    };

    for (auto const& size : kInvalidSizes)
    {
        SCOPED_TRACE("size='" + size + "'");
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), size);
        EXPECT_THROW(runRoundTrip(params, 4096), std::exception);
    }

    // whitespace handling — lexical_cast may or may not strip; treat as invalid
    std::vector<std::string> const kWhitespaceSizes = {"4096 ", " 4096"};
    for (auto const& size : kWhitespaceSizes)
    {
        SCOPED_TRACE("size='" + size + "'");
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), size);
        EXPECT_THROW(runRoundTrip(params, 4096), std::exception);
    }
}

TEST(NuDBFactory, log_messages)
{
    // valid custom block size emits info log
    {
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), "8192");
        test::CaptureSink sink(beast::Severity::Info);
        beast::Journal const journal(sink);

        DummyScheduler scheduler;
        [[maybe_unused]] auto const backend =
            Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);

        EXPECT_TRUE(sink.messages().contains("Using custom NuDB block size: 8192"));
    }

    // invalid block size throws with informative message
    {
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), "5000");
        test::CaptureSink sink(beast::Severity::Warning);
        beast::Journal const journal(sink);
        DummyScheduler scheduler;
        try
        {
            auto const backend =
                Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
            FAIL() << "expected exception for invalid block size 5000";
        }
        catch (std::exception const& e)
        {
            std::string const what{e.what()};
            EXPECT_TRUE(what.contains("Invalid nudb_block_size: 5000"));
            EXPECT_TRUE(what.contains("Must be power of 2 between 4096 and 32768"));
        }
    }

    // non-numeric value throws
    {
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), "invalid");
        test::CaptureSink sink(beast::Severity::Warning);
        beast::Journal const journal(sink);
        DummyScheduler scheduler;
        try
        {
            auto const backend =
                Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
            FAIL() << "expected exception for non-numeric block size";
        }
        catch (std::exception const& e)
        {
            std::string const what{e.what()};
            EXPECT_TRUE(what.contains("Invalid nudb_block_size value: invalid"));
        }
    }
}

TEST(NuDBFactory, power_of_two_validation)
{
    std::vector<std::pair<std::string, bool>> const kCASES = {
        {"4095", false},   // just below minimum
        {"4096", true},    // minimum valid
        {"4097", false},   // not power of 2
        {"8192", true},    // valid power of 2
        {"8193", false},   // not power of 2
        {"16384", true},   // valid power of 2
        {"32768", true},   // maximum valid
        {"32769", false},  // just above maximum
        {"65536", false},  // power of 2 but too large
    };

    for (auto const& [size, shouldWork] : kCASES)
    {
        SCOPED_TRACE("size=" + size + " shouldWork=" + (shouldWork ? "true" : "false"));
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), size);
        test::CaptureSink sink(beast::Severity::Warning);
        beast::Journal const journal(sink);
        DummyScheduler scheduler;
        try
        {
            auto const backend =
                Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
            EXPECT_TRUE(shouldWork);
        }
        catch (std::exception const& e)
        {
            // A throw is only expected for sizes that should NOT work; if a
            // valid size throws, fail here instead of silently matching the
            // message below (which would mask the regression).
            EXPECT_FALSE(shouldWork);
            std::string const what{e.what()};
            EXPECT_TRUE(what.contains("Invalid nudb_block_size"));
        }
    }
}

TEST(NuDBFactory, both_constructor_variants)
{
    TempDir const tempDir;
    auto const params = makeSection(tempDir.path(), "16384");
    DummyScheduler scheduler;
    beast::Journal const journal(TestSink::instance());

    auto const backend1 = Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
    EXPECT_NE(backend1, nullptr);
    ASSERT_NO_FATAL_FAILURE(runRoundTrip(params, 16384));

    // Test second constructor (with nudb::context)
    // Note: This would require access to nudb::context, which might not be
    // easily testable without more complex setup. For now, we test that
    // the factory can create backends with the first constructor.
}

TEST(NuDBFactory, configuration_parsing)
{
    // basic valid format emits success log
    {
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), "8192");
        test::CaptureSink sink(beast::Severity::Info);
        beast::Journal const journal(sink);
        DummyScheduler scheduler;
        [[maybe_unused]] auto const backend =
            Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
        EXPECT_TRUE(sink.messages().contains("Using custom NuDB block size"));
    }

    // Test whitespace handling separately since lexical_cast behavior may vary
    std::vector<std::string> const kWhitespaceFormats = {" 8192", "8192 "};
    for (auto const& format : kWhitespaceFormats)
    {
        SCOPED_TRACE("format='" + format + "'");
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), format);
        test::CaptureSink sink(beast::Severity::Debug);
        beast::Journal const journal(sink);
        DummyScheduler scheduler;
        EXPECT_ANY_THROW(Manager::instance().makeBackend(params, megabytes(4), scheduler, journal));
    }
}

struct UndecodableRecord
{
    std::string name;
    // The first byte is the type of the encoding.
    std::vector<std::uint8_t> value;
};

class NuDBUndecodableRecord : public testing::TestWithParam<UndecodableRecord>
{
};

TEST_P(NuDBUndecodableRecord, is_reported_as_corrupt)
{
    TempDir const tempDir;
    auto const params = makeSection(tempDir.path());
    DummyScheduler scheduler;
    beast::Journal const journal(TestSink::instance());
    auto const batch = createPredictableBatch(2, 12345);
    auto const& good = batch[0];
    auto const& corrupt = batch[1];

    auto backend = Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
    backend->open();
    backend->store(good);
    backend->close();

    ASSERT_NO_FATAL_FAILURE(insertRaw(tempDir.path(), corrupt->getHash(), GetParam().value));

    backend->open();
    std::shared_ptr<NodeObject> object;
    Status status = Status::Ok;
    EXPECT_NO_THROW(status = backend->fetch(corrupt->getHash(), &object));
    EXPECT_EQ(status, Status::DataCorrupt);
    EXPECT_EQ(object, nullptr);

    // Other records stay readable.
    EXPECT_EQ(backend->fetch(good->getHash(), &object), Status::Ok);
    ASSERT_NE(object, nullptr);
    EXPECT_TRUE(isSame(object, good));
    backend->close();
}

INSTANTIATE_TEST_SUITE_P(
    NuDBFactory,
    NuDBUndecodableRecord,
    testing::Values(
        UndecodableRecord{.name = "lz4_payload", .value = {1, 100, 0xff, 0xff, 0xff, 0xff}},
        UndecodableRecord{.name = "lz4_without_payload", .value = {1, 100}},
        UndecodableRecord{.name = "short_compressed_inner_node", .value = {2, 0x80, 0x00, 1, 2, 3}},
        UndecodableRecord{.name = "short_full_inner_node", .value = {3, 1, 2, 3}},
        UndecodableRecord{.name = "unknown_type", .value = {9, 1, 2, 3}},
        UndecodableRecord{.name = "incomplete_type", .value = {0x80}}),
    [](auto const& info) { return info.param.name; });

TEST(NuDBFactory, data_persistence)
{
    std::vector<std::string> const kBlockSizes = {"4096", "8192", "16384", "32768"};
    for (auto const& size : kBlockSizes)
    {
        SCOPED_TRACE("size=" + size);
        TempDir const tempDir;
        auto const params = makeSection(tempDir.path(), size);
        DummyScheduler scheduler;
        beast::Journal const journal(TestSink::instance());

        // Create test data
        auto const batch = createPredictableBatch(50, 54321);

        // Store data
        {
            auto backend =
                Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
            backend->open();
            storeBatch(*backend, batch);
            backend->close();
        }

        // Retrieve data in new backend instance
        {
            auto backend =
                Manager::instance().makeBackend(params, megabytes(4), scheduler, journal);
            backend->open();
            auto const copy = fetchCopyOfBatch(*backend, batch);
            EXPECT_EQ(batch, copy);
            backend->close();
        }
    }
}

}  // namespace xrpl::node_store
