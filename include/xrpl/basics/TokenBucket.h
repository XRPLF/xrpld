#pragma once

#include <xrpl/basics/UnorderedContainers.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <limits>
#include <list>
#include <string>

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
    using ClockType = std::chrono::steady_clock;
    using time_point = ClockType::time_point;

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

/**
 * One `TokenBucket` per key, all with the same rate and burst, in bounded memory.
 *
 * A key idle long enough for its bucket to refill to the burst is dropped, since a new bucket
 * starts full. When `maxKeys` buckets are held, a new key replaces the least recently used one.
 * Not thread-safe.
 */
class TokenBuckets
{
public:
    using time_point = TokenBucket::time_point;

    /**
     * @param rate Tokens each bucket gains per second.
     * @param burst Most tokens each bucket holds at once.
     * @param maxKeys Most buckets held at once; at least one.
     */
    TokenBuckets(double rate, double burst, std::size_t maxKeys)
        : rate_(rate)
        , burst_(burst)
        , maxKeys_(std::max<std::size_t>(maxKeys, 1))
        , refill_(rate > 0 ? burst / rate : std::numeric_limits<double>::infinity())
    {
    }

    /**
     * Take one token from the bucket of `key` at `now`, creating it full if absent.
     *
     * @return true if a token was taken.
     */
    bool
    consume(std::string const& key, time_point now)
    {
        expire(now);
        auto it = index_.find(key);
        if (it == index_.end())
        {
            if (index_.size() >= maxKeys_)
            {
                index_.erase(lru_.front().key);
                lru_.pop_front();
            }
            lru_.push_back({.key = key, .bucket = TokenBucket(rate_, burst_, now), .used = now});
            it = index_.emplace(key, std::prev(lru_.end())).first;
        }
        else
        {
            lru_.splice(lru_.end(), lru_, it->second);
            it->second->used = std::max(it->second->used, now);
        }
        return it->second->bucket.consume(now);
    }

    /**
     * @return The number of keys holding a bucket.
     */
    [[nodiscard]] std::size_t
    size() const
    {
        return index_.size();
    }

private:
    struct Slot
    {
        std::string key;
        TokenBucket bucket;
        time_point used;
    };

    // Drops the buckets idle long enough to be full again, least recently used first.
    void
    expire(time_point now)
    {
        while (!lru_.empty() && now - lru_.front().used >= refill_)
        {
            index_.erase(lru_.front().key);
            lru_.pop_front();
        }
    }

    double rate_;
    double burst_;
    std::size_t maxKeys_;
    // Time an empty bucket takes to refill to the burst.
    std::chrono::duration<double> refill_;
    // Least recently used first.
    std::list<Slot> lru_;
    HardenedHashMap<std::string, std::list<Slot>::iterator> index_;
};

}  // namespace xrpl
