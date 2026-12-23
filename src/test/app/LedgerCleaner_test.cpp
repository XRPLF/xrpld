#include <test/app/ThrowingNodeStore.h>
#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/jss.h>

#include <chrono>
#include <condition_variable>
#include <format>
#include <functional>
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
public:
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
        std::unique_lock lock(mutex_);
        ended_.wait_for(lock, kHangGuard, [this] { return outcome_.has_value(); });
        return std::exchange(outcome_, std::nullopt);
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

private:
    class Sink : public beast::Journal::Sink
    {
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

        void
        write(beast::Severity level, std::string const& text) override
        {
            if (!text.starts_with(kPassLine))
                return;

            {
                std::scoped_lock const lock(owner_.mutex_);
                owner_.outcome_ = text.substr(kPassLine.size());
            }
            owner_.ended_.notify_all();
        }

        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }

    private:
        PassLogs& owner_;
    };

    static constexpr std::chrono::seconds kHangGuard{10};

    std::mutex mutex_;
    std::condition_variable ended_;
    std::optional<std::string> outcome_;
};

}  // namespace

struct LedgerCleaner_test : public beast::unit_test::Suite
{
    /**
     * @brief Get the cleaner's report on itself, as the print admin command gives it.
     *
     * @param env The environment to run in.
     * @return The report.
     */
    static json::Value
    report(jtx::Env& env)
    {
        return env.rpc("print", "ledgercleaner")[jss::result]["ledgercleaner"];
    }

    /**
     * @brief Ask the cleaner, through its admin command, to check one ledger in full, and wait
     * for the pass to end.
     *
     * @param env The environment to run in.
     * @param logs The log manager of the environment.
     * @param seq The ledger to clean.
     * @return How the pass ended, as PassLogs::waitForPassEnd() gives it.
     */
    std::optional<std::string>
    cleanAndWait(jtx::Env& env, PassLogs& logs, LedgerIndex seq)
    {
        json::Value params;
        params[jss::ledger] = seq;
        auto const reply = env.rpc("json", "ledger_cleaner", to_string(params));
        BEAST_EXPECT(reply[jss::result][jss::status] == "success");
        return logs.waitForPassEnd();
    }

    void
    testPassThatThrows(
        char const* name,
        std::function<void(ThrowingNodeStore&)> const& arm,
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
        env.app().getNodeStore().sweep();
        arm(store);
        auto const outcome = cleanAndWait(env, passLogs, target);
        store.arm(false);

        // The handler for this kind of exception abandoned the pass, which left no range. The
        // later steps need an idle cleaner, so the test stops here if it did not.
        if (!BEAST_EXPECT(outcome == std::format("{}{}", kStoppedByException, exception)))
            return;
        BEAST_EXPECT(report(env)[jss::status] == "idle");
        auto const thrown = store.thrown();
        BEAST_EXPECT(thrown > 0);

        // The thread is still there: a pass over another ledger runs to its end. A pass that
        // cannot clean its ledger tries again without limit, so a pass that ended cleaned it.
        if (!BEAST_EXPECT(cleanAndWait(env, passLogs, target - 1) == kEnded))
            return;
        BEAST_EXPECT(report(env)[jss::status] == "idle");

        // The ledger whose read threw can be cleaned as well, now that the store can be read.
        if (!BEAST_EXPECT(cleanAndWait(env, passLogs, target) == kEnded))
            return;
        BEAST_EXPECT(report(env)[jss::status] == "idle");

        BEAST_EXPECT(store.thrown() == thrown);
    }

    void
    testRequestThatFailsToParse()
    {
        testcase("A request that fails to parse changes nothing");

        jtx::Env env{*this};
        BEAST_EXPECT(report(env)[jss::status] == "idle");

        // The ledger is valid and the lower bound is not. No ledger has this sequence, so a pass
        // over it would not end.
        json::Value params;
        params[jss::ledger] = env.closed()->header().seq + 1;
        params[jss::min_ledger] = -1;
        auto const reply = env.rpc("json", "ledger_cleaner", to_string(params));
        BEAST_EXPECT(reply[jss::result][jss::status] == "error");

        // The request recorded no range, so there is nothing to wait for.
        BEAST_EXPECT(report(env)[jss::status] == "idle");
    }

    void
    testRequestBeforeStart()
    {
        testcase("A request made before the thread starts wakes the thread");

        // A startup command runs before the cleaner thread starts. The range of this one is
        // empty, so the pass that it wakes the thread for ends at once.
        auto cfg = jtx::envconfig();
        cfg->section(Sections::kRpcStartup)
            .append(R"({"command":"ledger_cleaner","min_ledger":2,"max_ledger":1})");
        auto logs = std::make_unique<PassLogs>();
        auto& passLogs = *logs;
        jtx::Env env{*this, std::move(cfg), std::move(logs), beast::Severity::Info};

        // The status reports the range until a pass clears it, and no second request is made.
        if (!BEAST_EXPECT(passLogs.waitForPassEnd() == kEnded))
            return;
        BEAST_EXPECT(report(env)[jss::status] == "idle");
    }

    void
    run() override
    {
        testPassThatThrows(
            "A pass that throws leaves the cleaner usable",
            [](auto& store) { store.arm(true); },
            ThrowingNodeStore::kReadError);
        testPassThatThrows(
            "A pass that throws a non-exception leaves the cleaner usable",
            [](auto& store) { store.armNotAnException(); },
            kUnknownType);
        testRequestThatFailsToParse();
        testRequestBeforeStart();
    }
};

BEAST_DEFINE_TESTSUITE(LedgerCleaner, app, xrpl);

}  // namespace xrpl::test
