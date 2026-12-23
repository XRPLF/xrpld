#include <test/app/ThrowingNodeStore.h>
#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>

#include <xrpld/app/ledger/InboundLedgers.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/Mutex.hpp>
#include <xrpl/basics/scope.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/jss.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace xrpl::test {

namespace {

// The start of the log line that the cleaner writes when a pass ends, and the ways it goes on.
constexpr std::string_view kPassLine = "Ledger cleaner pass ";
constexpr std::string_view kEnded = "ended";
constexpr std::string_view kStoppedByException = "stopped by exception: ";
constexpr std::string_view kUnknownType = "unknown type";

/**
 * @brief A log manager that tells the test how each cleaner pass ended.
 *
 * The cleaner writes one log line when a pass ends, after the status changed. The cleaner thread
 * writes and the test thread reads, so a mutex guards the outcome.
 */
class PassLogs : public Logs
{
    class Sink : public beast::Journal::Sink
    {
        PassLogs& owner_;

    public:
        /**
         * @brief Construct the sink.
         *
         * @param threshold The lowest severity that the sink gets.
         * @param owner The log manager that keeps the outcome.
         */
        Sink(beast::Severity threshold, PassLogs& owner)
            : beast::Journal::Sink(threshold, false), owner_(owner)
        {
        }

        /**
         * @brief Give the outcome of a pass to the log manager, if the line is that of an ended
         * pass.
         *
         * @param level The severity of the line, which is not used.
         * @param text The log line.
         */
        void
        write(beast::Severity level, std::string const& text) override
        {
            if (!text.starts_with(kPassLine))
                return;

            // Made before the lock, so that the lock covers the move only.
            auto outcome = text.substr(kPassLine.size());
            *owner_.outcome_.lock() = std::move(outcome);
            owner_.ended_.notify_all();
        }

        /**
         * @brief Do what write() does, because the line of a pass counts at each threshold.
         *
         * @param level The severity of the line, which is not used.
         * @param text The log line.
         */
        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }
    };

    static constexpr std::chrono::seconds kHangGuard{10};

    // What followed kPassLine in the line of the last pass that ended, until the test takes it.
    Mutex<std::optional<std::string>> outcome_;
    std::condition_variable ended_;

public:
    /**
     * @brief Construct the log manager with a threshold that lets the line of a pass through.
     */
    PassLogs() : Logs{beast::Severity::Info}
    {
    }

    /**
     * @brief Wait for the cleaner to end one pass.
     *
     * @return The text that follows kPassLine in the log line of the pass, or nullopt if no pass
     * ended within the time limit, so that a pass that never ends fails the test and does not
     * hang it.
     */
    [[nodiscard]] std::optional<std::string>
    waitForPassEnd()
    {
        auto outcome = outcome_.lock<std::unique_lock>();
        ended_.wait_for(outcome, kHangGuard, [&outcome] { return outcome->has_value(); });
        return std::exchange(*outcome, std::nullopt);
    }

    /**
     * @brief Make a sink that looks for the line of an ended pass.
     *
     * @param partition The name of the log partition, which is not used.
     * @param threshold The lowest severity that the sink gets.
     * @return The sink.
     */
    std::unique_ptr<beast::Journal::Sink>
    makeSink(std::string const& partition, beast::Severity threshold) override
    {
        return std::make_unique<Sink>(threshold, *this);
    }
};

}  // namespace

struct LedgerCleaner_test : public beast::unit_test::Suite
{
    /**
     * @brief Get what the cleaner reports about itself, as the print admin command gives it.
     *
     * @param env The environment to run in.
     * @return The report of the cleaner.
     */
    static json::Value
    getReport(jtx::Env& env)
    {
        return env.rpc("print", "ledgercleaner")[jss::result]["ledgercleaner"];
    }

    /**
     * @brief Get whether the cleaner reports itself idle.
     *
     * @param env The environment to run in.
     * @return Whether the status of the cleaner is idle.
     */
    static bool
    isIdle(jtx::Env& env)
    {
        return getReport(env)[jss::status] == "idle";
    }

    /**
     * @brief Empty the cache of the node database, so that the next read of a ledger header
     * reaches the backend.
     *
     * A close leaves a job that can store the header again, which puts it back in the cache, so
     * every queued job ends first.
     *
     * @param env The environment to run in, whose node database has a cache age of zero.
     */
    static void
    emptyNodeCache(jtx::Env& env)
    {
        env.app().getJobQueue().rendezvous();
        env.app().getNodeStore().sweep();
    }

    /**
     * @brief Send a request to the cleaner through its admin command.
     *
     * @param env The environment to run in.
     * @param params The parameters of the request.
     * @return The status of the reply.
     */
    static json::Value
    requestClean(jtx::Env& env, json::Value const& params)
    {
        return env.rpc("json", "ledger_cleaner", to_string(params))[jss::result][jss::status];
    }

    /**
     * @brief Ask the cleaner, through its admin command, to check one ledger in full, and wait
     * for the pass to end.
     *
     * @param env The environment to run in.
     * @param logs The log manager of the environment.
     * @param seq The ledger to clean.
     * @return How the pass ended, as PassLogs::waitForPassEnd() gives it, or nullopt if the
     * command failed.
     */
    std::optional<std::string>
    cleanAndWait(jtx::Env& env, PassLogs& logs, LedgerIndex seq)
    {
        json::Value params;
        params[jss::ledger] = seq;
        // A command that failed starts no pass, so there is nothing to wait for.
        if (!BEAST_EXPECT(requestClean(env, params) == "success"))
            return std::nullopt;
        return logs.waitForPassEnd();
    }

    void
    testPassThatThrows(
        char const* name,
        ThrowingNodeStore::Failure failure,
        std::string_view exception)
    {
        testcase(name);

        // Declared before the Env, which reads through it until the Env is gone.
        ThrowingNodeStore store;
        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, store.makeConfig(), std::move(logs), beast::Severity::Info};

        env.close();
        env.close();
        env.close();
        auto const target = env.closed()->header().seq;

        // The node database cached what the closes stored. Emptied, so that the pass reads the
        // ledger header from the backend, and that read throws.
        emptyNodeCache(env);
        store.arm(failure);
        auto const outcome = cleanAndWait(env, passLogs, target);
        store.arm(ThrowingNodeStore::Failure::None);

        // The handler for this kind of exception abandoned the pass, which left no range. The
        // later steps need an idle cleaner, so the test stops here if it did not.
        if (!BEAST_EXPECTS(
                outcome == std::format("{}{}", kStoppedByException, exception),
                outcome.value_or("no pass ended")))
            return;
        BEAST_EXPECT(isIdle(env));
        auto const throwCount = store.throwCount();
        BEAST_EXPECT(throwCount > 0);

        // The thread is still there: a pass over another ledger runs to its end. A pass that
        // cannot clean its ledger tries again without limit, so a pass that ended cleaned it.
        if (!BEAST_EXPECT(cleanAndWait(env, passLogs, target - 1) == kEnded))
            return;
        BEAST_EXPECT(isIdle(env));

        // The ledger whose read threw can be cleaned as well, now that the store can be read.
        if (!BEAST_EXPECT(cleanAndWait(env, passLogs, target) == kEnded))
            return;
        BEAST_EXPECT(isIdle(env));

        BEAST_EXPECT(store.throwCount() == throwCount);
    }

    void
    testRequestThatFailsToParse()
    {
        testcase("A request that fails to parse changes nothing");

        jtx::Env env{*this};
        BEAST_EXPECT(isIdle(env));

        // The ledger is valid and the lower bound is not. No ledger has this sequence, so a pass
        // over it would not end.
        json::Value params;
        params[jss::ledger] = env.closed()->header().seq + 1;
        params[jss::min_ledger] = -1;
        BEAST_EXPECT(requestClean(env, params) == "error");

        // The request recorded no range, so there is nothing to wait for.
        BEAST_EXPECT(isIdle(env));
    }

    void
    testStopRequest()
    {
        testcase("A stop request records no range");

        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, jtx::envconfig(), std::move(logs), beast::Severity::Info};
        env.close();
        auto const closed = env.closed()->header().seq;
        if (!BEAST_EXPECT(isIdle(env)))
            return;

        // No ledger has this sequence, so a pass over it would not end, and the status would
        // report its range from the request on. The stop is the only thing that prevents it.
        json::Value params;
        params[jss::ledger] = closed + 1;
        params[jss::stop] = true;
        if (!BEAST_EXPECT(requestClean(env, params) == "success"))
            return;
        if (!BEAST_EXPECT(isIdle(env)))
            return;

        // The cleaner still takes a request.
        BEAST_EXPECT(cleanAndWait(env, passLogs, closed) == kEnded);
        BEAST_EXPECT(isIdle(env));
    }

    void
    testFlags()
    {
        testcase("The status reports the flags of a request");

        // Declared before the Env, which reads through both until the Env is gone.
        ThrowingNodeStore store;
        ThrowingNodeStore::Gate gate;
        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, store.makeConfig(), std::move(logs), beast::Severity::Info};

        env.close();
        auto const target = env.closed()->header().seq;

        // The status reports the flags only during a pass, so the pass waits at its first read of
        // the backend, which is that of the ledger header.
        emptyNodeCache(env);
        store.holdNextReadThenContinue(gate);
        {
            // Runs on every way out of this block, so the pass always goes on and the Env can stop.
            ScopeExit const release{[&gate] { gate.release(); }};

            json::Value start;
            start[jss::ledger] = target;
            if (!BEAST_EXPECT(requestClean(env, start) == "success"))
                return;
            if (!BEAST_EXPECT(gate.waitForRead()))
                return;

            struct FlagCase
            {
                json::StaticString flag;
                bool value;
                std::string_view checkNodes;
                std::string_view fixTxns;
            };
            static constexpr std::string_view kSet = "true";
            static constexpr std::string_view kClear = "false";
            auto const cases = std::to_array<FlagCase>({
                {.flag = jss::full, .value = false, .checkNodes = kClear, .fixTxns = kClear},
                {.flag = jss::fix_txns, .value = false, .checkNodes = kSet, .fixTxns = kClear},
                {.flag = jss::check_nodes, .value = false, .checkNodes = kClear, .fixTxns = kSet},
                {.flag = jss::full, .value = true, .checkNodes = kSet, .fixTxns = kSet},
                {.flag = jss::fix_txns, .value = true, .checkNodes = kClear, .fixTxns = kSet},
                {.flag = jss::check_nodes, .value = true, .checkNodes = kSet, .fixTxns = kClear},
            });

            // A request made during a pass replaces the flags of the status at once, and the held
            // pass cannot end, so each status below is that of the request before it.
            for (auto const& [flag, value, checkNodes, fixTxns] : cases)
            {
                // A request for one ledger sets the two flags and a request for a range clears
                // them, so the value of each case differs from what the request gives without it.
                json::Value params;
                if (value)
                {
                    params[jss::min_ledger] = target;
                    params[jss::max_ledger] = target;
                }
                else
                {
                    params[jss::ledger] = target;
                }
                params[flag] = value;
                if (!BEAST_EXPECT(requestClean(env, params) == "success"))
                    return;

                auto const report = getReport(env);
                auto const text = to_string(params);
                BEAST_EXPECTS(report[jss::status] == "running", text);
                BEAST_EXPECTS(report[jss::check_nodes] == std::string{checkNodes}, text);
                BEAST_EXPECTS(report[jss::fix_txns] == std::string{fixTxns}, text);
            }
        }

        // Each request was for the ledger that the pass works on, so the pass ends after it.
        BEAST_EXPECT(passLogs.waitForPassEnd() == kEnded);
        BEAST_EXPECT(isIdle(env));
    }

    void
    testStopDuringPass()
    {
        testcase("A stop request ends a pass after its current ledger");

        // Declared before the Env, which reads through both until the Env is gone.
        ThrowingNodeStore store;
        ThrowingNodeStore::Gate gate;
        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, store.makeConfig(), std::move(logs), beast::Severity::Info};

        env.close();
        env.close();
        auto const last = env.closed()->header();
        auto& inboundLedgers = env.app().getInboundLedgers();

        // A pass starts at the highest ledger of its range and acquires each ledger that it
        // cleans. It waits at its first read of the backend, which is that of the ledger header.
        emptyNodeCache(env);
        store.holdNextReadThenContinue(gate);
        {
            // Runs on every way out of this block, so the pass always goes on and the Env can stop.
            ScopeExit const release{[&gate] { gate.release(); }};

            json::Value range;
            range[jss::min_ledger] = last.seq - 1;
            range[jss::max_ledger] = last.seq;
            if (!BEAST_EXPECT(requestClean(env, range) == "success"))
                return;
            if (!BEAST_EXPECT(gate.waitForRead()))
                return;
            BEAST_EXPECT(!isIdle(env));
            BEAST_EXPECT(inboundLedgers.find(last.hash) != nullptr);

            // The stop removes the range at once, while the pass still works on its ledger.
            json::Value stop;
            stop[jss::stop] = true;
            if (!BEAST_EXPECT(requestClean(env, stop) == "success"))
                return;
            BEAST_EXPECT(isIdle(env));
        }

        // The pass completes its ledger and then finds no range, so it ends.
        if (!BEAST_EXPECT(passLogs.waitForPassEnd() == kEnded))
            return;
        BEAST_EXPECT(isIdle(env));

        // The pass did not go on to the other ledger of its range, so nothing acquired it.
        BEAST_EXPECT(inboundLedgers.find(last.hash) != nullptr);
        BEAST_EXPECT(inboundLedgers.find(last.parentHash) == nullptr);
    }

    void
    testRequestBeforeStart()
    {
        testcase("A request made before the thread starts wakes the thread");

        // A startup command runs before the cleaner thread starts. The range of this one is
        // empty, so the pass that it wakes the thread for ends at once.
        auto config = jtx::envconfig();
        config->section(Sections::kRpcStartup)
            .append(R"({"command":"ledger_cleaner","min_ledger":2,"max_ledger":1})");
        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, std::move(config), std::move(logs), beast::Severity::Info};

        // The status reports the range until a pass clears it, and no second request is made.
        if (!BEAST_EXPECT(passLogs.waitForPassEnd() == kEnded))
            return;
        BEAST_EXPECT(isIdle(env));
    }

    void
    run() override
    {
        testPassThatThrows(
            "A pass that throws leaves the cleaner usable",
            ThrowingNodeStore::Failure::StdException,
            ThrowingNodeStore::kReadError);
        testPassThatThrows(
            "A pass that throws a non-exception leaves the cleaner usable",
            ThrowingNodeStore::Failure::Other,
            kUnknownType);
        testRequestThatFailsToParse();
        testStopRequest();
        testFlags();
        testStopDuringPass();
        testRequestBeforeStart();
    }
};

BEAST_DEFINE_TESTSUITE(LedgerCleaner, app, xrpl);

}  // namespace xrpl::test
