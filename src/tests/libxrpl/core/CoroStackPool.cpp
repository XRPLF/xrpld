#include <xrpl/core/detail/CoroStackPool.h>

#include <boost/context/stack_context.hpp>
#include <boost/context/stack_traits.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

using namespace xrpl;

namespace {

constexpr std::size_t kStackSize = 64 * 1024;

std::size_t
mappedSize()
{
    auto const page = boost::context::stack_traits::page_size();
    return (((kStackSize + page - 1) / page) + 1) * page;
}

}  // namespace

TEST(CoroStackPool, reuses_released_stack)
{
    CoroStackPool pool(kStackSize, 2);
    auto first = pool.allocate();
    void const* const sp = first.sp;
    pool.deallocate(first);
    EXPECT_EQ(pool.idle(), 1u);

    auto second = pool.allocate();
    EXPECT_EQ(second.sp, sp);
    EXPECT_EQ(second.size, mappedSize());
    EXPECT_EQ(pool.mapped(), 1u);
    EXPECT_EQ(pool.idle(), 0u);
    pool.deallocate(second);
}

TEST(CoroStackPool, reused_stack_is_writable)
{
    CoroStackPool pool(kStackSize, 1);
    auto sctx = pool.allocate();
    pool.deallocate(sctx);
    sctx = pool.allocate();

    // Everything above the guard page at the bottom of the mapping is usable.
    auto const page = boost::context::stack_traits::page_size();
    char* const top = static_cast<char*>(sctx.sp);
    std::memset(top - (sctx.size - page), 0x5a, sctx.size - page);
    EXPECT_EQ(*(top - 1), 0x5a);
    pool.deallocate(sctx);
}

TEST(CoroStackPool, keeps_at_most_max_idle)
{
    CoroStackPool pool(kStackSize, 2);
    std::vector<boost::context::stack_context> stacks;
    stacks.reserve(3);
    for (int i = 0; i < 3; ++i)
        stacks.push_back(pool.allocate());
    EXPECT_EQ(pool.mapped(), 3u);

    for (auto& s : stacks)
        pool.deallocate(s);
    EXPECT_EQ(pool.idle(), 2u);

    stacks.clear();
    for (int i = 0; i < 3; ++i)
        stacks.push_back(pool.allocate());
    EXPECT_EQ(pool.mapped(), 4u);
    EXPECT_EQ(pool.idle(), 0u);
    for (auto& s : stacks)
        pool.deallocate(s);
}

TEST(CoroStackPool, allocators_share_one_pool)
{
    auto const pool = std::make_shared<CoroStackPool>(kStackSize, 1);
    PooledCoroStack first(pool);
    auto sctx = first.allocate();
    void const* const sp = sctx.sp;
    first.deallocate(sctx);

    PooledCoroStack second(pool);
    auto again = second.allocate();
    EXPECT_EQ(again.sp, sp);
    EXPECT_EQ(pool->mapped(), 1u);
    second.deallocate(again);
}
