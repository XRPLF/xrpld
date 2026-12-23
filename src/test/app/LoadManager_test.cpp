#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>
#include <test/unit_test/SuiteJournal.h>

#include <xrpld/app/main/LoadManager.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/UptimeClock.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/clock/manual_clock.h>
#include <xrpl/beast/insight/NullCollector.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/server/LoadFeeTrack.h>

#include <chrono>
#include <format>
#include <memory>
#include <string>
#include <string_view>

namespace xrpl::test {

class LoadManager_test : public beast::unit_test::Suite
{
    // A latency far above the target of the job type, so that the samples overload the queue.
    static constexpr std::chrono::seconds kOverloadLatency{60};

    // The load monitor drops a quarter of its samples, rounded up, for each second of its clock.
    // With four samples or fewer, that is one sample for each second, so the overload continues
    // for one second for each sample.
    static constexpr int kOverloadSamples = 4;

    /**
     * Makes a configuration in which the load manager updates the local load fee.
     *
     * @return The configuration.
     */
    static std::unique_ptr<Config>
    makeFeeUpdatesConfig()
    {
        return jtx::envconfig([](std::unique_ptr<Config> cfg) {
            cfg->localLoadFeeUpdatesEnabled = true;
            return cfg;
        });
    }

    /**
     * A load manager that only the test ticks, with a job queue and a fee track of its own.
     *
     * The load monitors of the job queue read a manual clock. Thus the load samples decay only
     * when the test advances that clock, and the jobs of the application add no samples. The
     * stall checks read a manual stopwatch that stays at its start time.
     */
    struct ManualLoadManager
    {
        beast::ManualClock<UptimeClock> uptime;
        TestStopwatch stallClock;
        JobQueue jobQueue;
        LoadFeeTrack feeTrack;
        std::unique_ptr<LoadManager> manager;

        /**
         * Stops the job queue, which waits for the jobs that report a fee change.
         */
        ~ManualLoadManager()
        {
            jobQueue.stop();
        }

        /**
         * Creates the job queue, the fee track and the load manager.
         *
         * @param env The environment that gives the configuration and the other services. It
         *     must outlive this object.
         */
        explicit ManualLoadManager(jtx::Env& env)
            : jobQueue(
                  1,
                  beast::insight::NullCollector::make(),
                  env.journal,
                  env.app().getLogs(),
                  env.app().getPerfLog(),
                  uptime)
            , feeTrack(env.journal)
            , manager(makeLoadManager(
                  jobQueue,
                  feeTrack,
                  env.app().getOPs(),
                  env.app().config(),
                  env.journal,
                  stallClock))
        {
        }

        ManualLoadManager(ManualLoadManager const&) = delete;
        ManualLoadManager&
        operator=(ManualLoadManager const&) = delete;

        /**
         * Overloads the job queue.
         */
        void
        overload()
        {
            jobQueue.addLoadEvents(JtClient, kOverloadSamples, kOverloadLatency);
        }

        /**
         * Advances the clock of the load monitors.
         *
         * The function first waits for the jobs of the queue. The load sample of each job is
         * then in its monitor before the time changes, so the sample decays with the others.
         *
         * @param elapsed The time to add to the clock.
         */
        void
        advanceUptime(std::chrono::seconds elapsed)
        {
            jobQueue.rendezvous();
            uptime.advance(elapsed);
        }
    };

    void
    testFeeUpdatesEnabled()
    {
        testcase("Fee updates enabled");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this, makeFeeUpdatesConfig()};
        ManualLoadManager parts{env};
        auto const& feeTrack = parts.feeTrack;
        if (!BEAST_EXPECT(!feeTrack.isLoadedLocal()))
            return;

        // The fee track ignores the first raise in a row, so the second tick raises the fee.
        parts.overload();
        parts.manager->tick();
        BEAST_EXPECT(feeTrack.getLocalFee() == LoadFeeTrack::getLoadBase());
        parts.manager->tick();
        auto const raisedFee = feeTrack.getLocalFee();
        if (!BEAST_EXPECT(raisedFee > LoadFeeTrack::getLoadBase()))
            return;

        // The overload ends when the last sample decays. A tick then lowers the fee.
        parts.advanceUptime(std::chrono::seconds{kOverloadSamples - 1});
        BEAST_EXPECT(parts.jobQueue.isOverloaded());
        parts.advanceUptime(1s);
        if (!BEAST_EXPECT(!parts.jobQueue.isOverloaded()))
            return;
        parts.manager->tick();
        BEAST_EXPECT(feeTrack.getLocalFee() < raisedFee);
    }

    void
    testFeeUpdatesEnabledNoOverload()
    {
        testcase("Fee updates enabled, no overload");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this, makeFeeUpdatesConfig()};
        ManualLoadManager parts{env};
        auto& feeTrack = parts.feeTrack;
        if (!BEAST_EXPECT(!parts.jobQueue.isOverloaded()))
            return;

        // Enough raises that one tick cannot make the fee normal again.
        static constexpr auto kRaises = 3uz;
        for (auto i = 0uz; i < kRaises; ++i)
            feeTrack.raiseLocalFee();
        auto const raisedFee = feeTrack.getLocalFee();
        if (!BEAST_EXPECT(raisedFee > LoadFeeTrack::getLoadBase()))
            return;

        // Each tick lowers the fee, until it is normal. The load sample of the job that reports
        // the first change decays before the second tick, so that job cannot overload the queue.
        parts.manager->tick();
        BEAST_EXPECT(feeTrack.getLocalFee() < raisedFee);
        BEAST_EXPECT(feeTrack.isLoadedLocal());
        parts.advanceUptime(1s);
        parts.manager->tick();
        BEAST_EXPECT(!feeTrack.isLoadedLocal());
    }

    void
    testFeeUpdatesDisabled()
    {
        testcase("Fee updates disabled");

        using namespace jtx;
        Env env{*this};
        if (!BEAST_EXPECT(!env.app().config().localLoadFeeUpdatesEnabled))
            return;
        ManualLoadManager parts{env};
        auto& feeTrack = parts.feeTrack;
        if (!BEAST_EXPECT(!parts.jobQueue.isOverloaded()))
            return;

        feeTrack.raiseLocalFee();
        feeTrack.raiseLocalFee();
        auto const raisedFee = feeTrack.getLocalFee();
        if (!BEAST_EXPECT(raisedFee > LoadFeeTrack::getLoadBase()))
            return;

        // A tick does not lower the raised fee while the job queue is not overloaded.
        parts.manager->tick();
        BEAST_EXPECT(feeTrack.getLocalFee() == raisedFee);

        // A tick does not raise the fee more while the job queue is overloaded.
        parts.overload();
        if (!BEAST_EXPECT(parts.jobQueue.isOverloaded()))
            return;
        parts.manager->tick();
        BEAST_EXPECT(feeTrack.getLocalFee() == raisedFee);
    }

    void
    testStallReports()
    {
        testcase("Stall reports");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        StreamSink sink{beast::Severity::Warning};
        TestStopwatch clock;
        auto const manager = makeLoadManager(
            env.app().getJobQueue(),
            env.app().getFeeTrack(),
            env.app().getOPs(),
            env.app().config(),
            beast::Journal{sink},
            clock);

        auto const reportCount = [&] {
            static constexpr std::string_view kReport = "Server stalled for ";
            auto const messages = sink.messages().str();
            auto count = 0uz;
            for (auto pos = messages.find(kReport); pos != std::string::npos;
                 pos = messages.find(kReport, pos + kReport.size()))
                ++count;
            return count;
        };
        auto const hasReport = [&](std::chrono::seconds stalled) {
            return sink.messages().str().contains(
                std::format("Server stalled for {} seconds.", stalled.count()));
        };
        auto const hasJobQueueState = [&] { return sink.messages().str().contains("JobQueue: "); };

        // From this stall time on, a report always has the state of the job queue. It has the
        // value of the limit that LoadManager::tick() keeps to itself.
        static constexpr auto kLongStall = 90s;

        // The longest stall that the detector does not report.
        static constexpr auto kShortStall = LoadManager::kStallReportInterval - 1s;

        // The detector does not report a stall before it is armed.
        clock.advance(LoadManager::kStallReportInterval);
        manager->tick();
        BEAST_EXPECT(reportCount() == 0);

        // The first report comes when the stall reaches the report interval.
        manager->activateStallDetector();
        clock.advance(kShortStall);
        manager->tick();
        BEAST_EXPECT(reportCount() == 0);
        clock.advance(1s);
        manager->tick();
        BEAST_EXPECT(reportCount() == 1);
        BEAST_EXPECT(hasReport(LoadManager::kStallReportInterval));

        // The next report comes at the next multiple of the report interval.
        clock.advance(1s);
        manager->tick();
        BEAST_EXPECT(reportCount() == 1);
        clock.advance(LoadManager::kStallReportInterval - 1s);
        manager->tick();
        BEAST_EXPECT(reportCount() == 2);
        BEAST_EXPECT(hasReport(2 * LoadManager::kStallReportInterval));

        // A heartbeat ends the stall.
        manager->heartbeat();
        clock.advance(kShortStall);
        manager->tick();
        BEAST_EXPECT(reportCount() == 2);

        // A long stall also reports the state of the job queue.
        clock.advance(kLongStall - kShortStall);
        manager->tick();
        BEAST_EXPECT(reportCount() == 3);
        BEAST_EXPECT(hasReport(kLongStall));
        BEAST_EXPECT(hasJobQueueState());
    }

public:
    void
    run() override
    {
        testFeeUpdatesEnabled();
        testFeeUpdatesEnabledNoOverload();
        testFeeUpdatesDisabled();
        testStallReports();
    }
};

BEAST_DEFINE_TESTSUITE(LoadManager, app, xrpl);

}  // namespace xrpl::test
