#pragma once

#include <algorithm>
#include <chrono>

namespace xrpl {

/**
 * Admits events at a sustained rate with bounded bursts.
 *
 * The bucket holds at most `burst` tokens, gains `rate` tokens per second and
 * starts full; each admitted event takes one token. Not thread-safe.
 */
class TokenBucket
{
public:
    using clock_type = std::chrono::steady_clock;
    using time_point = clock_type::time_point;

    /**
     * @param rate Tokens gained per second.
     * @param burst Most tokens held at once.
     * @param now The time the bucket starts, full.
     */
    TokenBucket(double rate, double burst, time_point now)
        : rate_(rate), burst_(burst), tokens_(burst), last_(now)
    {
    }

    /**
     * Change the rate and burst from `now`.
     *
     * Time before `now` refills at the old rate, then tokens above the new
     * burst are dropped.
     */
    void
    setRate(double rate, double burst, time_point now)
    {
        refill(now);
        rate_ = rate;
        burst_ = burst;
        tokens_ = std::min(tokens_, burst_);
    }

    /**
     * Take one token if the bucket holds one at `now`.
     *
     * @return true if a token was taken.
     */
    bool
    consume(time_point now)
    {
        refill(now);
        if (tokens_ < 1.0)
            return false;
        tokens_ -= 1.0;
        return true;
    }

    [[nodiscard]] double
    rate() const
    {
        return rate_;
    }

    [[nodiscard]] double
    burst() const
    {
        return burst_;
    }

private:
    // Adds the tokens gained since the last refill; an earlier `now` adds none.
    void
    refill(time_point now)
    {
        if (now <= last_)
            return;
        std::chrono::duration<double> const elapsed = now - last_;
        tokens_ = std::min(burst_, tokens_ + (rate_ * elapsed.count()));
        last_ = now;
    }

    double rate_;
    double burst_;
    double tokens_;
    time_point last_;
};

}  // namespace xrpl
