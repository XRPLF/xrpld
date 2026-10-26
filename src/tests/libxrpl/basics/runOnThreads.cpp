#include <xrpl/basics/runOnThreads.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace xrpl::test {

TEST(RunOnThreads, calls_each_index_once)
{
    constexpr std::size_t kCount = 1000;
    std::vector<std::atomic<int>> calls(kCount);
    runOnThreads(kCount, 4, [&](std::size_t i) { ++calls[i]; });
    for (auto const& c : calls)
        EXPECT_EQ(c.load(), 1);
}

TEST(RunOnThreads, no_index_makes_no_call)
{
    int calls = 0;
    runOnThreads(0, 4, [&](std::size_t) { ++calls; });
    EXPECT_EQ(calls, 0);
}

TEST(RunOnThreads, one_worker_runs_on_calling_thread_in_order)
{
    for (unsigned const workers : {0u, 1u})
    {
        std::vector<std::size_t> order;
        std::set<std::thread::id> threads;
        runOnThreads(5, workers, [&](std::size_t i) {
            order.push_back(i);
            threads.insert(std::this_thread::get_id());
        });
        EXPECT_EQ(order, (std::vector<std::size_t>{0, 1, 2, 3, 4}));
        ASSERT_EQ(threads.size(), 1u);
        EXPECT_EQ(*threads.begin(), std::this_thread::get_id());
    }
}

TEST(RunOnThreads, uses_at_most_workers_threads_caller_among_them)
{
    std::mutex mutex;
    std::set<std::thread::id> threads;
    std::atomic<int> waiting{0};
    // Every index waits until three have started, so three threads take part.
    runOnThreads(3, 8, [&](std::size_t) {
        {
            std::scoped_lock const lock(mutex);
            threads.insert(std::this_thread::get_id());
        }
        ++waiting;
        while (waiting.load() < 3)
            std::this_thread::yield();
    });
    EXPECT_EQ(threads.size(), 3u);
    EXPECT_TRUE(threads.contains(std::this_thread::get_id()));
}

TEST(RunOnThreads, rethrows_after_every_index_ran)
{
    constexpr std::size_t kCount = 64;
    std::atomic<std::size_t> calls{0};
    EXPECT_THROW(
        runOnThreads(
            kCount,
            4,
            [&](std::size_t i) {
                ++calls;
                if (i % 8 == 0)
                    throw std::runtime_error("index");
            }),
        std::runtime_error);
    EXPECT_EQ(calls.load(), kCount);
}

}  // namespace xrpl::test
