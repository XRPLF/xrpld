#include <xrpl/beast/utility/Zero.h>

#include <gtest/gtest.h>

namespace beast {

namespace {

struct AdlTester
{
};

int
signum(AdlTester)
{
    return 0;
}

namespace inner_adl_test {

struct AdlTester2
{
};

int
signum(AdlTester2)
{
    return 0;
}

}  // namespace inner_adl_test

struct IntegerWrapper
{
    int value;

    IntegerWrapper(int v) : value(v)
    {
    }

    [[nodiscard]] int
    signum() const
    {
        return value;
    }
};

// A signum that cannot report a negative value is not a signum.
struct BoolSignum
{
    [[nodiscard]] bool
    signum() const  // NOLINT(readability-convert-member-functions-to-static)
    {
        return false;
    }
};

struct UnsignedSignum
{
    [[nodiscard]] unsigned int
    signum() const  // NOLINT(readability-convert-member-functions-to-static)
    {
        return 0;
    }
};

struct AdlBoolSignum
{
};

[[maybe_unused]] bool
signum(AdlBoolSignum)
{
    return false;
}

template <class T>
concept EqualityComparableWithZero = requires(T const& t) {
    t == kZero;
    kZero == t;
};

template <class T>
concept OrderedAgainstZero = requires(T const& t) {
    t <=> kZero;
    kZero <=> t;
    t < kZero;
    kZero < t;
};

static_assert(EqualityComparableWithZero<IntegerWrapper>);
static_assert(OrderedAgainstZero<IntegerWrapper>);
static_assert(EqualityComparableWithZero<AdlTester>);
static_assert(OrderedAgainstZero<AdlTester>);

// These used to support `==` while failing to compile for `<=>`: the
// operators must be consistently absent instead.
static_assert(!EqualityComparableWithZero<BoolSignum>);
static_assert(!OrderedAgainstZero<BoolSignum>);
static_assert(!EqualityComparableWithZero<UnsignedSignum>);
static_assert(!OrderedAgainstZero<UnsignedSignum>);
static_assert(!EqualityComparableWithZero<AdlBoolSignum>);
static_assert(!OrderedAgainstZero<AdlBoolSignum>);

void
testLhsZero(IntegerWrapper x)
{
    EXPECT_EQ(x >= kZero, x.signum() >= 0);
    EXPECT_EQ(x > kZero, x.signum() > 0);
    EXPECT_EQ(x == kZero, x.signum() == 0);
    EXPECT_EQ(x != kZero, x.signum() != 0);
    EXPECT_EQ(x < kZero, x.signum() < 0);
    EXPECT_EQ(x <= kZero, x.signum() <= 0);
}

void
testRhsZero(IntegerWrapper x)
{
    EXPECT_EQ(kZero >= x, 0 >= x.signum());
    EXPECT_EQ(kZero > x, 0 > x.signum());
    EXPECT_EQ(kZero == x, 0 == x.signum());
    EXPECT_EQ(kZero != x, 0 != x.signum());
    EXPECT_EQ(kZero < x, 0 < x.signum());
    EXPECT_EQ(kZero <= x, 0 <= x.signum());
}

}  // namespace

TEST(Zero, lhs)
{
    testLhsZero(-7);
    testLhsZero(0);
    testLhsZero(32);
}

TEST(Zero, rhs)
{
    testRhsZero(-4);
    testRhsZero(0);
    testRhsZero(64);
}

TEST(Zero, adl)
{
    EXPECT_TRUE(AdlTester{} == kZero);
    EXPECT_TRUE(inner_adl_test::AdlTester2{} == kZero);
}

}  // namespace beast
