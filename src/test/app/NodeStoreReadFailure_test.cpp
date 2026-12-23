#include <test/app/ThrowingNodeStore.h>
#include <test/jtx/Env.h>

#include <xrpld/app/main/Application.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/Mutex.hpp>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/protocol/digest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace xrpl::test {

namespace {

// The start of the log line that the server writes when it starts its stop.
constexpr std::string_view kStopLine = "Server stopping";

// The shortest time from the failed reads to the stop. It is below the stop delay of the load
// manager, which reads a clock that counts whole seconds.
constexpr std::chrono::seconds kMinStopDelay{8};

/**
 * @brief A log manager that tells the test when the server starts its stop.
 *
 * The server writes one log line when it starts its stop, after it set its stop state. The load
 * manager thread writes and the test thread reads, so a mutex guards the flag.
 */
class StopLogs : public Logs
{
    class Sink : public beast::Journal::Sink
    {
        StopLogs& owner_;

    public:
        /**
         * @brief Construct the sink.
         *
         * @param threshold The lowest severity that the sink gets.
         * @param owner The log manager that keeps the flag.
         */
        Sink(beast::Severity threshold, StopLogs& owner)
            : beast::Journal::Sink(threshold, false), owner_(owner)
        {
        }

        /**
         * @brief Signal the test when the line is the line of the stop.
         *
         * @param level The severity of the line, which is not used.
         * @param text The text of the line.
         */
        void
        write(beast::Severity level, std::string const& text) override
        {
            if (!text.starts_with(kStopLine))
                return;

            *owner_.stopping_.lock() = true;
            owner_.signaled_.notify_all();
        }

        /**
         * @brief Handle a line that ignores the threshold in the same way as write().
         *
         * @param level The severity of the line, which is not used.
         * @param text The text of the line.
         */
        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }
    };

    // The server stops only after the reads stayed unhealthy for the stop delay of the load
    // manager, so the limit is longer than that delay.
    static constexpr std::chrono::seconds kHangGuard{30};

    Mutex<bool> stopping_;
    std::condition_variable signaled_;

public:
    /**
     * @brief Construct the log manager with a threshold that lets the line of the stop pass.
     */
    StopLogs() : Logs{beast::Severity::Warning}
    {
    }

    /**
     * @brief Wait for the server to start its stop.
     *
     * @return Whether the server started its stop. The wait has a time limit, so that a server
     *         that never stops fails the test and does not hang it.
     */
    [[nodiscard]] bool
    waitForStop()
    {
        auto lock = stopping_.lock<std::unique_lock>();
        return signaled_.wait_for(lock, kHangGuard, [&lock] { return *lock; });
    }

    /**
     * @brief Make a sink that looks for the line of the stop.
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

struct NodeStoreReadFailure_test : public beast::unit_test::Suite
{
    /**
     * @brief Read one record that is not in the store.
     *
     * @param env The environment to run in.
     * @param index Selects the key. Different indexes give different keys.
     * @return Whether the read threw.
     */
    static bool
    readThrows(jtx::Env& env, std::size_t index)
    {
        try
        {
            env.app().getNodeStore().fetchNodeObject(sha512Half(index));
        }
        catch (std::exception const&)
        {
            return true;
        }
        return false;
    }

    void
    testPersistentFailureStopsServer()
    {
        testcase("Reads of many different records that keep failing stop the server");

        // Declared before the Env, which reads through it until the Env is gone.
        ThrowingNodeStore store;
        auto logs = std::make_unique<StopLogs>();
        auto& stopLogs = *logs;
        jtx::Env env{*this, store.makeConfig(), std::move(logs), beast::Severity::Warning};

        BEAST_EXPECT(!env.app().isStopping());

        store.arm(ThrowingNodeStore::Failure::StdException);
        for (auto i = 0uz; i < node_store::Database::kMaxFailedReadKeys; ++i)
            BEAST_EXPECT(readThrows(env, i));

        // The server must not stop at the first unhealthy tick: the reads must stay unhealthy for
        // the stop delay of the load manager first.
        auto const start = std::chrono::steady_clock::now();
        if (!BEAST_EXPECT(stopLogs.waitForStop()))
            return;
        BEAST_EXPECT(env.app().isStopping());
        BEAST_EXPECT(std::chrono::steady_clock::now() - start >= kMinStopDelay);
    }

    void
    run() override
    {
        testPersistentFailureStopsServer();
    }
};

BEAST_DEFINE_TESTSUITE(NodeStoreReadFailure, app, xrpl);

}  // namespace xrpl::test
