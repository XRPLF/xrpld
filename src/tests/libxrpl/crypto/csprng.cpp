#include <xrpl/crypto/csprng.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

using namespace xrpl;

namespace {

// Large enough that an all-zero buffer or two equal buffers cannot occur by
// chance.
constexpr std::size_t kBufferSize = 32;

using Buffer = std::array<std::uint8_t, kBufferSize>;

/**
 * @brief Fill a buffer with random data from the default engine.
 *
 * @return The buffer.
 */
Buffer
randomBuffer()
{
    Buffer buffer{};
    cryptoPrng()(buffer.data(), buffer.size());
    return buffer;
}

}  // namespace

TEST(Csprng, get_values)
{
    auto& engine = cryptoPrng();
    auto const randVal = engine();
    EXPECT_GE(randVal, engine.min());
    EXPECT_LE(randVal, engine.max());
    uint16_t twoByte{0};
    engine(&twoByte, sizeof(uint16_t));
}

TEST(Csprng, buffer_is_filled)
{
    EXPECT_NE(randomBuffer(), Buffer{});
}

TEST(Csprng, calls_differ)
{
    EXPECT_NE(randomBuffer(), randomBuffer());

    auto& engine = cryptoPrng();
    EXPECT_NE(engine(), engine());
}

TEST(Csprng, zero_count_keeps_buffer)
{
    Buffer buffer{};
    cryptoPrng()(buffer.data(), 0);
    EXPECT_EQ(buffer, Buffer{});
}

TEST(Csprng, mix_entropy)
{
    auto& engine = cryptoPrng();
    EXPECT_NO_THROW(engine.mixEntropy());

    Buffer extra{};
    extra.fill(0x5A);
    EXPECT_NO_THROW(engine.mixEntropy(extra.data(), extra.size()));

    // The caller data is ignored without a size or without a buffer.
    EXPECT_NO_THROW(engine.mixEntropy(extra.data(), 0));
    EXPECT_NO_THROW(engine.mixEntropy(nullptr, extra.size()));

    EXPECT_NE(randomBuffer(), Buffer{});
    EXPECT_NE(randomBuffer(), randomBuffer());
}

TEST(Csprng, concurrent_use)
{
    constexpr std::size_t kThreads = 8;
    constexpr std::size_t kCallsPerThread = 2'000;
    // Each mix makes all threads reseed, so only some calls mix.
    constexpr std::size_t kMixInterval = 100;

    std::vector<std::vector<Buffer>> results(kThreads);
    {
        std::vector<std::jthread> threads;
        threads.reserve(kThreads);
        for (auto t = 0uz; t < kThreads; ++t)
        {
            threads.emplace_back([&out = results[t]] {
                out.reserve(kCallsPerThread);
                for (auto i = 0uz; i < kCallsPerThread; ++i)
                {
                    if (i % kMixInterval == 0)
                        cryptoPrng().mixEntropy();
                    out.push_back(randomBuffer());
                }
            });
        }
    }

    std::vector<Buffer> all;
    all.reserve(kThreads * kCallsPerThread);
    for (auto const& out : results)
        all.insert(all.end(), out.begin(), out.end());
    ASSERT_EQ(all.size(), kThreads * kCallsPerThread);

    // No thread got an empty buffer or a buffer that another call also got.
    EXPECT_EQ(std::ranges::count(all, Buffer{}), 0);
    std::ranges::sort(all);
    EXPECT_EQ(std::ranges::adjacent_find(all), all.end());
}
