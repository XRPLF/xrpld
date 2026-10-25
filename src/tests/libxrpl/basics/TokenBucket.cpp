#include <xrpl/basics/TokenBucket.h>

#include <gtest/gtest.h>

#include <chrono>

using namespace xrpl;
using namespace std::chrono_literals;

namespace {

TokenBucket::time_point const kT0{std::chrono::seconds{1'000}};

int
drain(TokenBucket& bucket, TokenBucket::time_point now, int attempts)
{
    int admitted = 0;
    for (int i = 0; i < attempts; ++i)
    {
        if (bucket.consume(now))
            ++admitted;
    }
    return admitted;
}

}  // namespace

TEST(TokenBucket, starts_full_and_admits_the_burst)
{
    TokenBucket bucket(10.0, 5.0, kT0);
    EXPECT_EQ(drain(bucket, kT0, 100), 5);
    EXPECT_FALSE(bucket.consume(kT0));
}

TEST(TokenBucket, refills_at_the_rate)
{
    TokenBucket bucket(10.0, 5.0, kT0);
    EXPECT_EQ(drain(bucket, kT0, 5), 5);
    EXPECT_FALSE(bucket.consume(kT0 + 50ms));
    EXPECT_EQ(drain(bucket, kT0 + 250ms, 100), 2);
    EXPECT_EQ(drain(bucket, kT0 + 320ms, 100), 1);
}

TEST(TokenBucket, refill_stops_at_the_burst)
{
    TokenBucket bucket(10.0, 5.0, kT0);
    EXPECT_EQ(drain(bucket, kT0, 100), 5);
    EXPECT_EQ(drain(bucket, kT0 + 10s, 100), 5);
}

TEST(TokenBucket, sustained_rate)
{
    // 256 attempts 1/256 s apart at 64 per second add a quarter token each, so
    // they admit the starting token plus one per four attempts.
    TokenBucket bucket(64.0, 1.0, kT0);
    std::chrono::nanoseconds const step{3'906'250};
    int admitted = 0;
    for (int i = 0; i < 256; ++i)
    {
        if (bucket.consume(kT0 + (step * i)))
            ++admitted;
    }
    EXPECT_EQ(admitted, 64);
}

TEST(TokenBucket, earlier_time_does_not_refill)
{
    TokenBucket bucket(10.0, 1.0, kT0);
    EXPECT_TRUE(bucket.consume(kT0));
    EXPECT_FALSE(bucket.consume(kT0 - 10s));
    EXPECT_FALSE(bucket.consume(kT0));
    EXPECT_TRUE(bucket.consume(kT0 + 150ms));
}

TEST(TokenBucket, set_rate_applies_from_now)
{
    TokenBucket bucket(10.0, 5.0, kT0);
    EXPECT_EQ(drain(bucket, kT0, 5), 5);
    bucket.setRate(1.0, 1.0, kT0);
    EXPECT_DOUBLE_EQ(bucket.rate(), 1.0);
    EXPECT_DOUBLE_EQ(bucket.burst(), 1.0);
    EXPECT_FALSE(bucket.consume(kT0 + 500ms));
    EXPECT_TRUE(bucket.consume(kT0 + 1'100ms));
    EXPECT_FALSE(bucket.consume(kT0 + 1'100ms));
}

TEST(TokenBucket, set_rate_clamps_tokens_to_the_new_burst)
{
    TokenBucket bucket(10.0, 5.0, kT0);
    bucket.setRate(10.0, 2.0, kT0);
    EXPECT_EQ(drain(bucket, kT0, 100), 2);
}

TEST(TokenBucket, zero_rate_never_refills)
{
    TokenBucket bucket(0.0, 1.0, kT0);
    EXPECT_TRUE(bucket.consume(kT0));
    EXPECT_FALSE(bucket.consume(kT0 + 1'000s));
}
