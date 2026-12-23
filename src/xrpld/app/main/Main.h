#pragma once

#include <xrpld/core/Config.h>

#include <filesystem>
#include <format>
#include <string>
#include <vector>

namespace xrpl {

/**
 * Whether setup read a config file.
 */
enum class ConfigRead : bool { No = false, Yes };

/**
 * Whether a positional argument selects the RPC client.
 */
enum class RpcClientMode : bool { No = false, Yes };

/**
 * Whether the absence of a config file must end the run.
 *
 * Config::setup throws for a file it found but could not read, so reaching here
 * with nothing read means the search found no file at all. That is fatal only
 * for a server start, because the RPC client runs without one.
 *
 * @param configRead Whether setup read a config file.
 * @param rpcClientMode Whether a positional argument selects the RPC client.
 * @return True when the run cannot continue.
 */
[[nodiscard]] inline bool
missingConfigIsFatal(ConfigRead configRead, RpcClientMode rpcClientMode)
{
    return configRead == ConfigRead::No && rpcClientMode == RpcClientMode::No;
}

/**
 * The text that names the directories where the config file search found no
 * file.
 *
 * @param searched The directories that Config::setup tried, in search order.
 * @return The text to write to the console, with a line for each directory.
 */
[[nodiscard]] inline std::string
configSearchReport(std::vector<std::filesystem::path> const& searched)
{
    auto report = std::format(
        "No {} or {} found. Searched:\n", Config::kConfigFileName, Config::kConfigLegacyName);
    for (auto const& directory : searched)
        report += std::format("  {}\n", directory.string());
    return report;
}

}  // namespace xrpl
