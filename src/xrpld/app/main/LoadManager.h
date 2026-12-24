#pragma once

#include <xrpl/basics/Mutex.hpp>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/utility/Journal.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <thread>

namespace xrpl {

class Config;
class JobQueue;
class LoadFeeTrack;
class NetworkOPs;

/**
 * Runs a thread that checks for server stalls once a tick.
 *
 * The same tick updates the local load fee.
 *
 * While the job queue is overloaded, a tick asks LoadFeeTrack to raise the
 * local load fee. Otherwise it asks LoadFeeTrack to lower it. No other
 * production code raises or lowers that fee. After stop() the fee stays
 * where it is. When Config::localLoadFeeUpdatesEnabled is false, ticks skip
 * this update. The fee then stays normal. The stall checks still run.
 *
 * @code
 *   Application --start(), activateStallDetector(), stop()--> LoadManager
 *   NetworkOPs  --heartbeat()---------------------------------> LoadManager
 *
 *   LoadManager thread, once a tick
 *        |
 *        +-- stall check, when armed --> warning logs, then logicError()
 *        +-- if Config::localLoadFeeUpdatesEnabled
 *              JobQueue::isOverloaded()
 *                true  --> LoadFeeTrack::raiseLocalFee()
 *                false --> LoadFeeTrack::lowerLocalFee()
 *                fee changed --> job --> NetworkOPs::reportFeeChange()
 * @endcode
 *
 * A caller must stop it before the job queue and the other services its
 * thread calls. Application does so at shutdown.
 *
 * The stall checks read time from the clock passed to makeLoadManager(). The
 * thread itself sleeps on the real steady clock, one tick interval at a time.
 * A test can pass a TestStopwatch and call tick() in place of the thread, so
 * a stall shows up without waiting for it in real time.
 */
class LoadManager
{
    /**
     * Creates a LoadManager that does not run its thread yet.
     *
     * @param jobQueue The job queue whose load decides the fee update. It also
     *     runs the job that reports a fee change.
     * @param feeTrack The fee track whose local load fee a tick raises or lowers.
     * @param ops The service that reports a fee change.
     * @param config The configuration that enables or disables the fee update.
     * @param journal Where stall reports and fee changes are logged.
     * @param clock The time source for heartbeats and stall checks.
     */
    LoadManager(
        JobQueue& jobQueue,
        LoadFeeTrack& feeTrack,
        NetworkOPs& ops,
        Config const& config,
        beast::Journal journal,
        Stopwatch const& clock);

public:
    /**
     * How long the thread sleeps between ticks.
     *
     * Stall reports need a tick in every second, or one can be skipped.
     */
    static constexpr std::chrono::milliseconds kTickInterval{std::chrono::seconds{1}};

    /**
     * How long a stall lasts before it is first reported. Further reports
     * follow at each multiple of it.
     */
    static constexpr std::chrono::seconds kStallReportInterval{10};

    /**
     * How long a stall lasts before its reports become fatal.
     *
     * From then on each report also has the state of the job queue.
     */
    static constexpr std::chrono::seconds kStallFatalLogMessageTimeLimit{90};

    LoadManager() = delete;
    LoadManager(LoadManager const&) = delete;
    LoadManager&
    operator=(LoadManager const&) = delete;

    /**
     * Destroy the manager.
     *
     * The destructor returns only after the thread has stopped.
     */
    ~LoadManager();

    /**
     * Turn on stall detection.
     *
     * The stall detector begins in a disabled state. After this function
     * is called, it will report stalls using a separate thread whenever
     * the reset function is not called at least once per 10 seconds.
     *
     * @see heartbeat
     */
    // VFALCO NOTE it seems that the stall detector has an "armed" state
    //             to prevent it from going off during program startup if
    //             there's a lengthy initialization operation taking place?
    void
    activateStallDetector();

    /**
     * Reset the stall detection timer.
     *
     * A dedicated thread monitors the stall timer, and if too much
     * time passes it will produce log warnings.
     */
    void
    heartbeat();

    //--------------------------------------------------------------------------

    void
    start();

    void
    stop();

    /**
     * Does the work of one tick.
     *
     * It checks for a stall when the detector is armed. Then it updates the
     * fee, if Config::localLoadFeeUpdatesEnabled is true. It calls
     * raiseLocalFee() while the job queue is overloaded. Otherwise it calls
     * lowerLocalFee(). When the fee changed, it posts a job that calls
     * NetworkOPs::reportFeeChange().
     *
     * The thread calls it once a tick. Any thread can call it.
     */
    void
    tick();

private:
    /**
     * Runs the thread until stop() is called.
     *
     * It sleeps one tick interval at a time and calls tick() after each one.
     */
    void
    run();

private:
    JobQueue& jobQueue_;
    LoadFeeTrack& feeTrack_;
    NetworkOPs& ops_;
    Config const& config_;
    beast::Journal const journal_;
    Stopwatch const& clock_;

    /**
     * The state that the thread and its callers share.
     */
    struct State
    {
        // Whether stop() was called.
        bool stop = false;

        // Whether the stall detector is on.
        bool armed = false;

        // The time of the last heartbeat.
        Stopwatch::TimePoint lastHeartbeat;
    };

    std::thread thread_;
    Mutex<State> state_;

    // Wakes the thread when stop() is called. The thread waits on it with the lock of state_.
    std::condition_variable cv_;

    friend std::unique_ptr<LoadManager>
    makeLoadManager(
        JobQueue& jobQueue,
        LoadFeeTrack& feeTrack,
        NetworkOPs& ops,
        Config const& config,
        beast::Journal journal,
        Stopwatch const& clock);
};

/**
 * Creates a LoadManager.
 *
 * Call start() to run its thread.
 *
 * The LoadManager keeps a reference to each service and to the clock, so they
 * must outlive it.
 *
 * @param jobQueue The job queue whose load decides the fee update. It also
 *     runs the job that reports a fee change.
 * @param feeTrack The fee track whose local load fee a tick raises or lowers.
 * @param ops The service that reports a fee change.
 * @param config The configuration that enables or disables the fee update.
 * @param journal Where stall reports and fee changes are logged.
 * @param clock The time source for heartbeats and stall checks.
 * @return The new LoadManager.
 */
std::unique_ptr<LoadManager>
makeLoadManager(
    JobQueue& jobQueue,
    LoadFeeTrack& feeTrack,
    NetworkOPs& ops,
    Config const& config,
    beast::Journal journal,
    Stopwatch const& clock);

}  // namespace xrpl
