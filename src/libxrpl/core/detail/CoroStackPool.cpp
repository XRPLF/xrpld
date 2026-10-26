#include <xrpl/core/detail/CoroStackPool.h>

#include <boost/context/stack_context.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>

#ifdef __SANITIZE_ADDRESS__
#define XRPL_CORO_STACK_ASAN 1
#elifdef __has_feature
#if __has_feature(address_sanitizer)
#define XRPL_CORO_STACK_ASAN 1
#endif
#endif

#ifdef XRPL_CORO_STACK_ASAN
#include <sanitizer/asan_interface.h>
#endif

namespace xrpl {

CoroStackPool::CoroStackPool(std::size_t stackSize, std::size_t maxIdle)
    : system_(stackSize), maxIdle_(maxIdle)
{
    // Reserved up front so deallocate never allocates.
    idle_.reserve(maxIdle_);
}

CoroStackPool::~CoroStackPool()
{
    for (auto& sctx : idle_)
        system_.deallocate(sctx);
}

boost::context::stack_context
CoroStackPool::allocate()
{
    {
        std::scoped_lock const lock(mutex_);
        if (!idle_.empty())
        {
            auto const sctx = idle_.back();
            idle_.pop_back();
            return sctx;
        }
    }
    auto const sctx = system_.allocate();
    std::scoped_lock const lock(mutex_);
    ++mapped_;
    return sctx;
}

/**
 * The stack goes back on the idle list with its pages still mapped and its
 * guard page still PROT_NONE. Under AddressSanitizer the stack's shadow memory
 * is cleared first: the frames that switched away from a finished coroutine
 * never return, so their redzones would otherwise stay marked for the next
 * coroutine on the same stack. munmap runs outside the lock.
 */
void
CoroStackPool::deallocate(boost::context::stack_context& sctx) noexcept
{
#ifdef XRPL_CORO_STACK_ASAN
    ASAN_UNPOISON_MEMORY_REGION(static_cast<char*>(sctx.sp) - sctx.size, sctx.size);
#endif
    {
        std::scoped_lock const lock(mutex_);
        if (idle_.size() < maxIdle_)
        {
            idle_.push_back(sctx);
            return;
        }
    }
    system_.deallocate(sctx);
}

std::uint64_t
CoroStackPool::mapped() const
{
    std::scoped_lock const lock(mutex_);
    return mapped_;
}

std::size_t
CoroStackPool::idle() const
{
    std::scoped_lock const lock(mutex_);
    return idle_.size();
}

}  // namespace xrpl
