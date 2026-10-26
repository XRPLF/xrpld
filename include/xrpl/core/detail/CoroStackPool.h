#pragma once

#include <boost/context/protected_fixedsize_stack.hpp>
#include <boost/context/stack_context.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * Coroutine stack size (1.5 MB). Increased from 1 MB because
 * ASAN-instrumented deep call stacks exceeded the original limit.
 */
constexpr std::size_t kCoroStackSize = 1536 * 1024;

/**
 * Guard-paged coroutine stacks kept for reuse.
 *
 * A stack released by a finished coroutine is held on a bounded idle list and
 * handed to the next coroutine instead of being unmapped, so a steady stream of
 * coroutines maps and unmaps no memory. Each stack keeps the PROT_NONE guard
 * page that boost::context::protected_fixedsize_stack places below it. Thread safe.
 */
class CoroStackPool
{
public:
    /**
     * @param stackSize Usable bytes of each stack, rounded up to whole pages.
     * @param maxIdle Most released stacks held for reuse; a stack released
     *     while this many are idle is unmapped.
     */
    CoroStackPool(std::size_t stackSize, std::size_t maxIdle);

    ~CoroStackPool();

    CoroStackPool(CoroStackPool const&) = delete;
    CoroStackPool&
    operator=(CoroStackPool const&) = delete;

    /**
     * Hands out an idle stack, or maps a new one when none is idle.
     * @throws std::bad_alloc when a new stack cannot be mapped.
     */
    boost::context::stack_context
    allocate();

    /**
     * Holds the stack for reuse, or unmaps it when `maxIdle` stacks are idle.
     */
    void
    deallocate(boost::context::stack_context& sctx) noexcept;

    /**
     * Stacks mapped from the system since construction.
     */
    [[nodiscard]] std::uint64_t
    mapped() const;

    /**
     * Stacks currently held for reuse.
     */
    [[nodiscard]] std::size_t
    idle() const;

private:
    boost::context::protected_fixedsize_stack system_;
    std::size_t const maxIdle_;
    mutable std::mutex mutex_;
    std::vector<boost::context::stack_context> idle_;
    std::uint64_t mapped_ = 0;
};

/**
 * Boost.Context StackAllocator drawing stacks from a shared CoroStackPool.
 *
 * A coroutine holds its allocator until its stack is released, so the shared
 * ownership keeps the pool alive while any stack it handed out is in use.
 */
class PooledCoroStack
{
public:
    explicit PooledCoroStack(std::shared_ptr<CoroStackPool> pool) noexcept : pool_(std::move(pool))
    {
    }

    boost::context::stack_context
    allocate()
    {
        return pool_->allocate();
    }

    void
    deallocate(boost::context::stack_context& sctx) noexcept
    {
        pool_->deallocate(sctx);
    }

private:
    std::shared_ptr<CoroStackPool> pool_;
};

}  // namespace xrpl
