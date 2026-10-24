#pragma once

#include <chrono>
#include <mutex>
#include <optional>

namespace xrpl {

/**
 * Coalesces consensus checks requested by events into at most one check per
 * interval.
 *
 * A peer proposal or an acquired transaction set requests a check. The first
 * request arms one check, delayed so that checks start at least `interval`
 * apart; requests made while that check is pending are absorbed by it. A
 * request made after the pending check has started arms the next one, so the
 * last event of a burst is always followed by a check.
 *
 * Thread safe.
 */
class ConsensusCheckThrottle
{
public:
    using time_point = std::chrono::steady_clock::time_point;

    explicit ConsensusCheckThrottle(std::chrono::milliseconds interval) : interval_(interval)
    {
    }

    /**
     * Request a check.
     *
     * @param now The current time.
     * @return The delay after which the caller runs the check, or nothing when
     *         a check is already pending.
     */
    std::optional<std::chrono::milliseconds>
    request(time_point now)
    {
        std::scoped_lock const lock(mutex_);
        if (pending_)
            return std::nullopt;
        pending_ = true;
        if (!lastStart_)
            return std::chrono::milliseconds{0};
        auto const ready = *lastStart_ + interval_;
        if (ready <= now)
            return std::chrono::milliseconds{0};
        return std::chrono::ceil<std::chrono::milliseconds>(ready - now);
    }

    /**
     * Record that the pending check starts.
     *
     * @param now The current time.
     */
    void
    started(time_point now)
    {
        std::scoped_lock const lock(mutex_);
        pending_ = false;
        lastStart_ = now;
    }

private:
    std::chrono::milliseconds const interval_;
    std::mutex mutex_;
    bool pending_ = false;
    std::optional<time_point> lastStart_;
};

}  // namespace xrpl
