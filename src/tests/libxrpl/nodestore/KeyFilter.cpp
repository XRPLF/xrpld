#include <xrpl/nodestore/detail/KeyFilter.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/rngfill.h>
#include <xrpl/beast/xor_shift_engine.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace xrpl::node_store {

namespace {

uint256
randomKey(beast::XorShiftEngine& rng)
{
    uint256 key;
    beast::rngfill(key.begin(), key.size(), rng);
    return key;
}

}  // namespace

TEST(KeyFilter, every_inserted_key_is_reported)
{
    constexpr std::size_t kKeys = 1'000'000;
    constexpr std::uint64_t kSeed = 1;

    KeyFilter filter;
    beast::XorShiftEngine insertRng(kSeed);
    for (std::size_t i = 0; i < kKeys; ++i)
        filter.insert(randomKey(insertRng));

    beast::XorShiftEngine checkRng(kSeed);
    std::size_t missed = 0;
    for (std::size_t i = 0; i < kKeys; ++i)
    {
        if (!filter.mayContain(randomKey(checkRng)))
            ++missed;
    }
    EXPECT_EQ(missed, 0u);
}

TEST(KeyFilter, absent_keys_are_rejected_at_ten_million_entries)
{
    constexpr std::size_t kInserted = 10'000'000;
    constexpr std::size_t kAbsent = 1'000'000;

    KeyFilter filter;
    beast::XorShiftEngine insertRng(2);
    for (std::size_t i = 0; i < kInserted; ++i)
        filter.insert(randomKey(insertRng));

    beast::XorShiftEngine absentRng(3);
    std::size_t falsePositives = 0;
    for (std::size_t i = 0; i < kAbsent; ++i)
    {
        if (filter.mayContain(randomKey(absentRng)))
            ++falsePositives;
    }
    // Below 1 percent; 4 probes over 2^27 bits give about 0.44 percent.
    EXPECT_LT(falsePositives, kAbsent / 100);
}

}  // namespace xrpl::node_store
