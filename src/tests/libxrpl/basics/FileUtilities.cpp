#include <xrpl/basics/FileUtilities.h>

#include <tests/libxrpl/helpers/FileDirGuard.h>

#include <xrpl/basics/ByteUtilities.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <system_error>

namespace xrpl {

TEST(FileUtilitiesTest, get_file_contents)
{
    constexpr char const* kExpectedContents = "This file is very short. That's all we need.";

    test::FileDirGuard const file(
        uniqueRandomPath(std::filesystem::temp_directory_path(), "xrpl-file-utilities-"),
        "test_file",
        "This is temporary text that should get overwritten",
        /* useCounter */ false);

    std::error_code ec;
    auto const path = file.file();

    writeFileContents(ec, path, kExpectedContents);
    EXPECT_FALSE(ec);

    {
        // Test with no max
        auto const good = getFileContents(ec, path);
        EXPECT_FALSE(ec);
        EXPECT_EQ(good, kExpectedContents);
    }

    {
        // Test with large max
        auto const good = getFileContents(ec, path, kilobytes(1));
        EXPECT_FALSE(ec);
        EXPECT_EQ(good, kExpectedContents);
    }

    {
        // Test with small max
        auto const bad = getFileContents(ec, path, 16);
        EXPECT_TRUE(ec && ec.value() == static_cast<int>(std::errc::file_too_large));
        EXPECT_TRUE(bad.empty());
    }
}

}  // namespace xrpl
