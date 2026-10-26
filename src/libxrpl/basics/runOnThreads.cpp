#include <xrpl/basics/runOnThreads.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace xrpl {

void
runOnThreads(std::size_t count, unsigned workers, std::function<void(std::size_t)> const& fn)
{
    std::atomic<std::size_t> next{0};
    std::mutex errorMutex;
    std::exception_ptr error;
    auto work = [&] {
        for (auto i = next++; i < count; i = next++)
        {
            try
            {
                fn(i);
            }
            catch (...)
            {
                std::scoped_lock const lock(errorMutex);
                if (!error)
                    error = std::current_exception();
            }
        }
    };
    auto const threads = std::min<std::size_t>(std::max(workers, 1u), count);
    std::vector<std::thread> pool;
    pool.reserve(threads > 0 ? threads - 1 : 0);
    for (std::size_t i = 1; i < threads; ++i)
        pool.emplace_back(work);
    work();
    for (auto& th : pool)
        th.join();
    if (error)
        std::rethrow_exception(error);
}

}  // namespace xrpl
