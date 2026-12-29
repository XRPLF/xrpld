#include <xrpl/basics/WaitCountingMutex.h>

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>

namespace xrpl {

namespace {

// A mutex that another thread always holds: try_lock() fails, and lock() throws.
struct ThrowingMutex
{
    void
    lock()
    {
        throw std::runtime_error("lock failed");
    }

    bool
    try_lock()
    {
        return false;
    }

    void
    unlock()
    {
    }
};

}  // namespace

TEST(WaitCountingMutexTest, a_lock_that_throws_leaves_no_caller_counted_as_waiting)
{
    WaitCountingMutex<ThrowingMutex> mutex;
    EXPECT_THROW(mutex.lock(), std::runtime_error);

    // With no caller counted, it returns at once without yielding.
    EXPECT_EQ(
        mutex.yieldToWaiters(std::chrono::milliseconds(100)),
        std::chrono::steady_clock::duration::zero());
}

}  // namespace xrpl
