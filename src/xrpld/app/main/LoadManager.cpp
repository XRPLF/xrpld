#include <xrpld/app/main/LoadManager.h>

#include <xrpld/core/Config.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/to_string.h>  // IWYU pragma: keep
#include <xrpl/server/LoadFeeTrack.h>
#include <xrpl/server/NetworkOPs.h>

#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace xrpl {

LoadManager::LoadManager(
    JobQueue& jobQueue,
    LoadFeeTrack& feeTrack,
    NetworkOPs& ops,
    Config const& config,
    beast::Journal journal,
    Stopwatch const& clock)
    : jobQueue_(jobQueue)
    , feeTrack_(feeTrack)
    , ops_(ops)
    , config_(config)
    , journal_(journal)
    , clock_(clock)
{
}

LoadManager::~LoadManager()
{
    try
    {
        stop();
    }
    catch (std::exception const& ex)
    {
        // Swallow the exception in a destructor.
        JLOG(journal_.warn()) << "std::exception in ~LoadManager.  " << ex.what();
    }
}

//------------------------------------------------------------------------------

void
LoadManager::activateStallDetector()
{
    auto const now = clock_.now();
    auto state = state_.lock();
    state->armed = true;
    state->lastHeartbeat = now;
}

void
LoadManager::heartbeat()
{
    auto const heartbeat = clock_.now();
    state_.lock()->lastHeartbeat = heartbeat;
}

//------------------------------------------------------------------------------

void
LoadManager::start()
{
    JLOG(journal_.debug()) << "Starting";
    XRPL_ASSERT(!thread_.joinable(), "xrpl::LoadManager::start : thread not joinable");

    thread_ = std::thread{&LoadManager::run, this};
}

void
LoadManager::stop()
{
    {
        auto state = state_.lock();
        state->stop = true;
        // There is at most one thread waiting on this condition.
        cv_.notify_all();
    }
    if (thread_.joinable())
    {
        JLOG(journal_.debug()) << "Stopping";
        thread_.join();
    }
}

//------------------------------------------------------------------------------

void
LoadManager::run()
{
    beast::setCurrentThreadName("LoadManager");

    using namespace std::chrono_literals;
    using ClockType = std::chrono::steady_clock;

    auto nextTick = ClockType::now();

    while (true)
    {
        // After a late wakeup, wait a full interval from now rather than
        // replaying every missed tick back-to-back, which would raise the
        // fee several times at once.
        nextTick += kTickInterval;
        if (auto const now = ClockType::now(); nextTick < now)
            nextTick = now + kTickInterval;

        {
            auto state = state_.lock<std::unique_lock>();
            if (cv_.wait_until(state, nextTick, [&state] { return state->stop; }))
                break;
        }

        tick();
    }
}

void
LoadManager::tick()
{
    // Copy the shared state under the lock, and use the copy outside it.
    auto const state = *state_.lock();

    // Measure the amount of time we have been stalled, in seconds.
    using namespace std::chrono;
    auto const timeSpentStalled = duration_cast<seconds>(clock_.now() - state.lastHeartbeat);

    static constexpr auto kStallFatalLogMessageTimeLimit = 90s;
    static constexpr auto kStallLogicErrorTimeLimit = 600s;

    if (state.armed && (timeSpentStalled >= kStallReportInterval))
    {
        // Report the stalled condition every kStallReportInterval.
        if ((timeSpentStalled % kStallReportInterval) == 0s)
        {
            if (timeSpentStalled < kStallFatalLogMessageTimeLimit)
            {
                JLOG(journal_.warn())
                    << "Server stalled for " << timeSpentStalled.count() << " seconds.";

                if (jobQueue_.isOverloaded())
                {
                    JLOG(journal_.warn()) << "JobQueue: " << jobQueue_.getJson(0);
                }
            }
            else
            {
                JLOG(journal_.fatal())
                    << "Server stalled for " << timeSpentStalled.count() << " seconds.";
                JLOG(journal_.fatal()) << "JobQueue: " << jobQueue_.getJson(0);
            }
        }

        // A stall that reaches kStallLogicErrorTimeLimit means the stall
        // resolution code has failed. That is a logic error.
        if (timeSpentStalled >= kStallLogicErrorTimeLimit)
        {
            JLOG(journal_.fatal()) << "LogicError: Fatal server stall detected. Stalled time: "
                                   << timeSpentStalled.count() << "s";
            JLOG(journal_.fatal()) << "JobQueue: " << jobQueue_.getJson(0);
            logicError("Fatal server stall detected");
        }
    }

    if (!config_.localLoadFeeUpdatesEnabled)
        return;

    bool change = false;
    if (jobQueue_.isOverloaded())
    {
        JLOG(journal_.info()) << "Raising local fee (JQ overload): " << jobQueue_.getJson(0);
        change = feeTrack_.raiseLocalFee();
    }
    else
    {
        change = feeTrack_.lowerLocalFee();
    }

    if (change)
    {
        // VFALCO TODO replace this with a Listener / observer and
        // subscribe in NetworkOPs or Application.
        //
        // Report from a job. A stall that holds the TxQ lock then cannot
        // block this thread or its stall checks. NetworkOPs outlives every
        // job. The queue refuses jobs only once it starts to stop.
        jobQueue_.addJob(JtClientFeeChange, "ReportFee", [&ops = ops_] { ops.reportFeeChange(); });
    }
}

//------------------------------------------------------------------------------

std::unique_ptr<LoadManager>
makeLoadManager(
    JobQueue& jobQueue,
    LoadFeeTrack& feeTrack,
    NetworkOPs& ops,
    Config const& config,
    beast::Journal journal,
    Stopwatch const& clock)
{
    return std::unique_ptr<LoadManager>{
        new LoadManager{jobQueue, feeTrack, ops, config, journal, clock}};
}

}  // namespace xrpl
