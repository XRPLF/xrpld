#pragma once

#include <xrpl/basics/scope.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace xrpl {

/**
 * A mutex that counts the callers of lock() that find it held.
 *
 * A thread that does long work in pieces under the lock calls yieldToWaiters() between the
 * pieces, so that those callers take the lock before the thread takes it again.
 *
 * @tparam Mutex The mutex it wraps, with lock(), try_lock() and unlock().
 */
template <class Mutex>
class WaitCountingMutex
{
public:
    void
    lock()
    {
        if (mutex_.try_lock())
            return;
        waiting_.fetch_add(1, std::memory_order_relaxed);
        ScopeExit const waited([this] { waiting_.fetch_sub(1, std::memory_order_relaxed); });
        mutex_.lock();
    }

    bool
    try_lock()
    {
        return mutex_.try_lock();
    }

    void
    unlock()
    {
        mutex_.unlock();
    }

    /**
     * Yields the processor while a caller of lock() waits.
     *
     * It stops yielding when no caller waits or once `cap` has passed; the last yield can end
     * later. Call it while this thread does not hold the lock.
     *
     * @param cap The time after which it starts no new yield.
     * @return The time spent; zero when no caller waits.
     */
    std::chrono::steady_clock::duration
    yieldToWaiters(std::chrono::steady_clock::duration cap) const
    {
        if (waiting_.load(std::memory_order_relaxed) == 0)
            return {};
        auto const start = std::chrono::steady_clock::now();
        std::chrono::steady_clock::duration spent{};
        do
        {
            std::this_thread::yield();
            spent = std::chrono::steady_clock::now() - start;
        } while (waiting_.load(std::memory_order_relaxed) != 0 && spent < cap);
        return spent;
    }

private:
    Mutex mutex_;
    std::atomic<int> waiting_{0};
};

}  // namespace xrpl
