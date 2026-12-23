#include <xrpld/app/main/Main.h>

#include <xrpld/core/Config.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace xrpl {

namespace {

/**
 * One row of the truth table of missingConfigIsFatal.
 */
struct MissingConfigCase
{
    /**
     * Name of the row in the test output.
     */
    std::string_view name;

    /**
     * Whether setup read a config file.
     */
    ConfigRead configRead;

    /**
     * Whether the run is an RPC client run.
     */
    RpcClientMode rpcClientMode;

    /**
     * The result that missingConfigIsFatal must return.
     */
    bool fatal;
};

// A config file that was read is never fatal. When the search found nothing,
// the RPC client runs anyway and a server does not.
constexpr MissingConfigCase kMissingConfigCases[] = {
    {
        .name = "read_in_rpc_mode",
        .configRead = ConfigRead::Yes,
        .rpcClientMode = RpcClientMode::Yes,
        .fatal = false,
    },
    {
        .name = "read_for_a_server_start",
        .configRead = ConfigRead::Yes,
        .rpcClientMode = RpcClientMode::No,
        .fatal = false,
    },
    {
        .name = "search_found_nothing_in_rpc_mode",
        .configRead = ConfigRead::No,
        .rpcClientMode = RpcClientMode::Yes,
        .fatal = false,
    },
    {
        .name = "search_found_nothing_for_a_server_start",
        .configRead = ConfigRead::No,
        .rpcClientMode = RpcClientMode::No,
        .fatal = true,
    },
};

}  // namespace

struct MissingConfigIsFatalTest : ::testing::TestWithParam<MissingConfigCase>
{
};

TEST_P(MissingConfigIsFatalTest, returns_the_expected_result)
{
    auto const& testCase = GetParam();
    EXPECT_EQ(missingConfigIsFatal(testCase.configRead, testCase.rpcClientMode), testCase.fatal);
}

INSTANTIATE_TEST_SUITE_P(
    MissingConfigIsFatal,
    MissingConfigIsFatalTest,
    ::testing::ValuesIn(kMissingConfigCases),
    [](::testing::TestParamInfo<MissingConfigCase> const& info) {
        return std::string{info.param.name};
    });

namespace {

/**
 * The first line of the report, built from the file names that the search
 * uses.
 *
 * @return The line that names the config files, with its newline.
 */
std::string
searchReportHeader()
{
    return std::format(
        "No {} or {} found. Searched:\n", Config::kConfigFileName, Config::kConfigLegacyName);
}

}  // namespace

TEST(ConfigSearchReport, names_every_directory_in_search_order)
{
    std::vector<std::filesystem::path> const searched{
        "/work",
        "/home/user/.config/xrpld",
        "/etc/xrpld",
    };

    EXPECT_EQ(
        configSearchReport(searched),
        searchReportHeader() +
            "  /work\n"
            "  /home/user/.config/xrpld\n"
            "  /etc/xrpld\n");
}

TEST(ConfigSearchReport, names_no_directory_when_none_was_searched)
{
    EXPECT_EQ(configSearchReport({}), searchReportHeader());
}

}  // namespace xrpl
