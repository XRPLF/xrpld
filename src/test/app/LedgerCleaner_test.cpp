#include <test/app/AcquireTestHelpers.h>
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

#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace xrpl::test {

namespace {

// The texts of the log line that the cleaner writes when an exception handler abandons a pass.
constexpr std::string_view kAbandonPrefix = "Ledger cleaner pass stopped by ";
constexpr std::string_view kExceptionReason = "exception: ";
constexpr std::string_view kUnknownReason = "an unknown exception";

/**
 * @brief A log manager that keeps the reason of the last pass that the cleaner abandoned.
 *
 * The cleaner thread writes the reason and the test thread reads it, so a mutex guards it.
 */
class AbandonLogs : public Logs
{
public:
    AbandonLogs() : Logs{beast::Severity::Debug}
    {
    }

    /**
     * @brief Get the reason of the last abandoned pass, and forget it.
     *
     * @return The text after the prefix of the log line, or an empty string if no pass was
     * abandoned since the last call.
     */
    [[nodiscard]] std::string
    take()
    {
        std::scoped_lock const lock(mutex_);
        return std::exchange(reason_, {});
    }

    /**
     * @brief Make a sink that looks for the abandon line in each log line.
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
         * @param owner The log manager that keeps the reason.
         */
        Sink(beast::Severity threshold, AbandonLogs& owner)
            : beast::Journal::Sink(threshold, false), owner_(owner)
        {
        }

        void
        write(beast::Severity level, std::string const& text) override
        {
            auto const at = text.find(kAbandonPrefix);
            if (at == std::string::npos)
                return;

            std::scoped_lock const lock(owner_.mutex_);
            owner_.reason_ = text.substr(at + kAbandonPrefix.size());
        }

        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }

    private:
        AbandonLogs& owner_;
    };

    std::mutex mutex_;
    std::string reason_;
};

}  // namespace

struct LedgerCleaner_test : public beast::unit_test::Suite
{
    /**
     * @brief Ask the cleaner, through its admin command, to check one ledger in full.
     *
     * @param env The environment to run in.
     * @param seq The ledger to clean.
     */
    void
    clean(jtx::Env& env, LedgerIndex seq)
    {
        json::Value params;
        params[jss::ledger] = seq;
        auto const reply = env.rpc("json", "ledger_cleaner", to_string(params));
        BEAST_EXPECT(reply[jss::result][jss::status] == "success");
    }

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
     * @brief Wait for the pass in progress to end.
     *
     * clean() records the range before it returns, so the report says "running" from then until
     * the pass ends.
     *
     * @param env The environment to run in.
     * @return Whether the cleaner went idle in time.
     */
    static bool
    waitForIdle(jtx::Env& env)
    {
        return waitFor([&env] { return report(env)[jss::status] == "idle"; });
    }

    /**
     * @brief Run one pass, and wait for it to end.
     *
     * @param env The environment to run in.
     * @param seq The ledger to clean.
     * @return Whether the cleaner went idle in time.
     */
    bool
    cleanAndWait(jtx::Env& env, LedgerIndex seq)
    {
        clean(env, seq);
        return waitForIdle(env);
    }

    void
    testPassThatThrows(
        char const* name,
        std::function<void(ThrowingNodeStore&)> const& arm,
        std::string const& reason)
    {
        testcase(name);

        // Declared before the Env, which reads through it until the Env is gone.
        ThrowingNodeStore store;
        auto logs = std::make_unique<AbandonLogs>();
        auto& abandonLogs = *logs;
        jtx::Env env{*this, store.makeConfig(), std::move(logs)};

        env.close();
        env.close();
        env.close();
        auto const target = env.closed()->header().seq;

        // The node database cached what the closes stored. Emptied, so that the pass reads the
        // ledger header from the backend, and that read throws.
        env.app().getNodeStore().sweep();
        arm(store);
        auto const idle = cleanAndWait(env, target);
        store.arm(false);
        // The later steps need an idle cleaner, so the test stops here.
        if (!BEAST_EXPECT(idle))
            return;

        auto const thrown = store.thrown();
        BEAST_EXPECT(thrown > 0);

        // The handler for this kind of exception abandoned the pass, which reports no range.
        BEAST_EXPECT(abandonLogs.take() == reason);
        auto const abandoned = report(env);
        BEAST_EXPECT(!abandoned.isMember(jss::min_ledger));
        BEAST_EXPECT(!abandoned.isMember(jss::max_ledger));

        // The thread is still there: a pass over another ledger runs to its end. A pass that
        // cannot clean its ledger tries again without limit. The pass is not abandoned either, so
        // idle with no log of a stopped pass means the ledger was cleaned.
        if (!BEAST_EXPECT(cleanAndWait(env, target - 1)))
            return;
        BEAST_EXPECT(abandonLogs.take().empty());

        // The ledger whose read threw can be cleaned as well, now that the store can be read.
        if (!BEAST_EXPECT(cleanAndWait(env, target)))
            return;
        BEAST_EXPECT(abandonLogs.take().empty());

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
        auto logs = std::make_unique<AbandonLogs>();
        auto& abandonLogs = *logs;
        jtx::Env env{*this, std::move(cfg), std::move(logs)};

        // The status reports the range until a pass clears it, and no second request is made.
        BEAST_EXPECT(waitForIdle(env));
        BEAST_EXPECT(abandonLogs.take().empty());
    }

    void
    run() override
    {
        testPassThatThrows(
            "A pass that throws leaves the cleaner usable",
            [](auto& store) { store.arm(true); },
            std::format("{}{}", kExceptionReason, ThrowingNodeStore::kReadError));
        testPassThatThrows(
            "A pass that throws a non-exception leaves the cleaner usable",
            [](auto& store) { store.armNotAnException(); },
            std::string{kUnknownReason});
        testRequestThatFailsToParse();
        testRequestBeforeStart();
    }
};

BEAST_DEFINE_TESTSUITE(LedgerCleaner, app, xrpl);

}  // namespace xrpl::test
