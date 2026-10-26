#pragma once

#include <cstddef>
#include <functional>

namespace xrpl {

/**
 * Calls `fn(0)` .. `fn(count - 1)` on up to `workers` threads, the calling
 * thread among them, each thread taking the next index until none is left.
 *
 * Returns once every call has returned. If any call threw, the first exception
 * caught is rethrown after the remaining indices have run.
 *
 * @param count   number of indices to run.
 * @param workers most threads to run on; 0 runs on the calling thread alone.
 * @param fn      called once for each index, on any of the threads.
 */
void
runOnThreads(std::size_t count, unsigned workers, std::function<void(std::size_t)> const& fn);

}  // namespace xrpl
