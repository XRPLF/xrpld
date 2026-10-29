#pragma once

#include <xrpld/core/Config.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>

#include <boost/algorithm/string/predicate.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * Logs that keep every line written to the "Perf" partition and drop the rest.
 */
class PerfLines : public Logs
{
public:
    using Fields = std::map<std::string, std::string>;

    struct Store
    {
        std::mutex mutex;
        std::vector<std::string> lines;

        void
        clear()
        {
            std::scoped_lock const lock(mutex);
            lines.clear();
        }

        /**
         * @return the `key=value` fields of every captured line whose first token is `event`
         */
        std::vector<Fields>
        events(std::string const& event)
        {
            std::vector<std::string> copy;
            {
                std::scoped_lock const lock(mutex);
                copy = lines;
            }
            std::vector<Fields> out;
            for (auto const& line : copy)
            {
                std::istringstream in(line);
                std::string token;
                if (!(in >> token) || token != event)
                    continue;
                Fields f;
                while (in >> token)
                {
                    auto const eq = token.find('=');
                    if (eq != std::string::npos)
                        f[token.substr(0, eq)] = token.substr(eq + 1);
                }
                out.push_back(std::move(f));
            }
            return out;
        }
    };

private:
    std::shared_ptr<Store> store_;

    class PerfSink : public beast::Journal::Sink
    {
        std::shared_ptr<Store> store_;

    public:
        PerfSink(beast::Severity threshold, std::shared_ptr<Store> store)
            : beast::Journal::Sink(threshold, false), store_(std::move(store))
        {
        }

        void
        write(beast::Severity, std::string const& text) override
        {
            std::scoped_lock const lock(store_->mutex);
            store_->lines.push_back(text);
        }

        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }
    };

    class NullSink : public beast::Journal::Sink
    {
    public:
        explicit NullSink(beast::Severity threshold) : beast::Journal::Sink(threshold, false)
        {
        }

        void
        write(beast::Severity, std::string const&) override
        {
        }

        void
        writeAlways(beast::Severity, std::string const&) override
        {
        }
    };

public:
    explicit PerfLines(std::shared_ptr<Store> store)
        : Logs(beast::Severity::Error), store_(std::move(store))
    {
    }

    std::unique_ptr<beast::Journal::Sink>
    makeSink(std::string const& partition, beast::Severity threshold) override
    {
        if (boost::iequals(partition, "Perf"))
            return std::make_unique<PerfSink>(threshold, store_);
        return std::make_unique<NullSink>(threshold);
    }
};

/**
 * @return `cfg` with an [rpc_startup] command that turns the Perf partition up to info
 */
inline std::unique_ptr<Config>
withPerfInfo(std::unique_ptr<Config> cfg)
{
    cfg->section(Sections::kRpcStartup)
        .append(R"({ "command": "log_level", "partition": "Perf", "severity": "info" })");
    return cfg;
}

}  // namespace xrpl::test
