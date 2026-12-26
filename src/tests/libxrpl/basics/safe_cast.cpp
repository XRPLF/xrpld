#include <xrpl/basics/safe_cast.h>

#include <gtest/gtest.h>

#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

using namespace xrpl;

namespace {

//------------------------------------------------------------------------------
// Integer classification
//
// SafeToCast<Src, Dest> is what decides whether a conversion belongs to
// safeCast or to unsafeCast, so it is tested directly: a conversion that is
// handed to the wrong helper is a hard error, which a test cannot observe.

// Widening without a change of signedness.
static_assert(SafeToCast<std::int8_t, std::int16_t>);
static_assert(SafeToCast<std::uint8_t, std::uint16_t>);
static_assert(SafeToCast<std::int32_t, std::int64_t>);
static_assert(SafeToCast<std::uint32_t, std::uint64_t>);

// The same type, at every width.
static_assert(SafeToCast<std::int8_t, std::int8_t>);
static_assert(SafeToCast<std::uint8_t, std::uint8_t>);
static_assert(SafeToCast<std::int64_t, std::int64_t>);
static_assert(SafeToCast<std::uint64_t, std::uint64_t>);
static_assert(SafeToCast<std::intmax_t, std::intmax_t>);
static_assert(SafeToCast<std::uintmax_t, std::uintmax_t>);

// Narrowing loses values.
static_assert(!SafeToCast<std::int16_t, std::int8_t>);
static_assert(!SafeToCast<std::uint16_t, std::uint8_t>);
static_assert(!SafeToCast<std::int64_t, std::int32_t>);
static_assert(!SafeToCast<std::uint64_t, std::uint32_t>);

// Unsigned to a wider signed type keeps every value. These are the casts the
// concept used to reject.
static_assert(SafeToCast<std::uint8_t, std::int16_t>);
static_assert(SafeToCast<std::uint16_t, std::int32_t>);
static_assert(SafeToCast<std::uint32_t, std::int64_t>);

// Signed to unsigned loses the negative values, however wide the destination.
// These are the casts the concept used to accept.
static_assert(!SafeToCast<std::int8_t, std::uint16_t>);
static_assert(!SafeToCast<std::int8_t, std::uint64_t>);
static_assert(!SafeToCast<std::int32_t, std::uint64_t>);

// The same width with a different signedness loses values in both directions.
static_assert(!SafeToCast<std::int8_t, std::uint8_t>);
static_assert(!SafeToCast<std::uint8_t, std::int8_t>);
static_assert(!SafeToCast<std::int32_t, std::uint32_t>);
static_assert(!SafeToCast<std::uint32_t, std::int32_t>);
static_assert(!SafeToCast<std::intmax_t, std::uintmax_t>);
static_assert(!SafeToCast<std::uintmax_t, std::intmax_t>);

// bool holds two values: everything can hold them, and nothing else fits.
static_assert(SafeToCast<bool, bool>);
static_assert(SafeToCast<bool, std::int8_t>);
static_assert(SafeToCast<bool, std::uint8_t>);
static_assert(SafeToCast<bool, std::uint64_t>);
static_assert(!SafeToCast<std::int8_t, bool>);
static_assert(!SafeToCast<std::uint8_t, bool>);
static_assert(!SafeToCast<int, bool>);

// The character types are classified by their range, like any other integer.
// Whether plain char is signed is up to the implementation, so the answer for
// the two casts that depend on it is derived instead of assumed.
static_assert(SafeToCast<char, int>);
static_assert(!SafeToCast<int, char>);
static_assert(SafeToCast<char, signed char> == std::is_signed_v<char>);
static_assert(SafeToCast<char, unsigned char> == std::is_unsigned_v<char>);
static_assert(SafeToCast<signed char, std::int8_t>);
static_assert(SafeToCast<unsigned char, std::uint8_t>);
static_assert(SafeToCast<char8_t, std::uint8_t>);
static_assert(SafeToCast<std::uint8_t, char8_t>);
static_assert(SafeToCast<char16_t, std::uint16_t>);
static_assert(SafeToCast<char32_t, std::uint32_t>);
static_assert(!SafeToCast<char16_t, std::uint8_t>);
static_assert(!SafeToCast<char32_t, std::int32_t>);

enum class Byte : std::uint8_t { Zero = 0, Max = 0xFF };
enum class Signed : std::int32_t { Lowest = std::numeric_limits<std::int32_t>::min(), One = 1 };

// The concept is about integers only.
static_assert(!SafeToCast<float, int>);
static_assert(!SafeToCast<int, double>);
static_assert(!SafeToCast<Byte, int>);
static_assert(!SafeToCast<int, Byte>);
static_assert(!SafeToCast<int*, std::uintptr_t>);

//------------------------------------------------------------------------------
// Which calls exist at all

template <class Dest, class Src>
concept HasSafeCast = requires(Src s) { safeCast<Dest>(s); };

template <class Dest, class Src>
concept HasUnsafeCast = requires(Src s) { unsafeCast<Dest>(s); };

template <class Dest, class Src>
concept HasCheckedCast = requires(Src s) { checkedCast<Dest>(s); };

// Integer to integer, integer to enumeration and enumeration to integer.
static_assert(HasSafeCast<int, short>);
static_assert(HasSafeCast<Byte, std::uint8_t>);
static_assert(HasSafeCast<unsigned, Byte>);
static_assert(HasUnsafeCast<short, int>);
static_assert(HasUnsafeCast<Byte, int>);
static_assert(HasUnsafeCast<std::uint8_t, Signed>);
static_assert(HasCheckedCast<short, int>);
static_assert(HasCheckedCast<Byte, int>);
static_assert(HasCheckedCast<int, Byte>);

// Nothing that is not an integer or an enumeration.
static_assert(!HasSafeCast<int, float>);
static_assert(!HasSafeCast<double, int>);
static_assert(!HasUnsafeCast<int, double>);
static_assert(!HasCheckedCast<float, int>);
static_assert(!HasSafeCast<std::uintptr_t, int*>);

// There is no enumeration to enumeration overload, on purpose.
static_assert(!HasSafeCast<Byte, Byte>);
static_assert(!HasSafeCast<Signed, Byte>);
static_assert(!HasUnsafeCast<Byte, Signed>);
static_assert(!HasCheckedCast<Byte, Signed>);

// The destination must be named: nothing deduces it from the source. This is
// the overload that used to return the underlying type of an enumeration.
template <class Src>
concept HasSafeCastWithoutDestination = requires(Src s) { safeCast(s); };

static_assert(!HasSafeCastWithoutDestination<Byte>);
static_assert(!HasSafeCastWithoutDestination<int>);

// Each helper returns the destination type and does not throw.
static_assert(std::same_as<decltype(safeCast<std::int64_t>(std::int32_t{})), std::int64_t>);
static_assert(std::same_as<decltype(unsafeCast<std::uint8_t>(int{})), std::uint8_t>);
static_assert(std::same_as<decltype(checkedCast<std::uint8_t>(int{})), std::uint8_t>);
static_assert(std::same_as<decltype(safeCast<Byte>(std::uint8_t{})), Byte>);
static_assert(noexcept(safeCast<std::int64_t>(std::int32_t{})));
static_assert(noexcept(unsafeCast<std::uint8_t>(int{})));
static_assert(noexcept(checkedCast<std::uint8_t>(int{})));

// Each helper can be used in a constant expression.
static_assert(safeCast<std::int64_t>(std::uint32_t{7}) == 7);
static_assert(unsafeCast<std::uint8_t>(0x1234) == 0x34);
static_assert(checkedCast<std::uint8_t>(200) == 200);
static_assert(safeCast<Byte>(std::uint8_t{0xFF}) == Byte::Max);
static_assert(safeCast<std::uint32_t>(Byte::Max) == 0xFFu);

//------------------------------------------------------------------------------
// Class hierarchies for safeDowncast

struct Base
{
    virtual ~Base() = default;
};

struct Derived : Base
{
};

struct Sibling : Base
{
};

// Left and Right each have a Base of their own, so Both has two of them.
struct Left : Base
{
};

struct Right : Base
{
};

struct Both : Left, Right
{
};

struct VirtualBase
{
    virtual ~VirtualBase() = default;
};

struct VirtualDerived : virtual VirtualBase
{
};

// No virtual function, so there is nothing for a runtime check to look at.
struct Plain
{
};

struct PlainDerived : Plain
{
};

struct Hidden : private Base
{
};

template <class Dest, class Src>
concept HasPointerDowncast = requires(Src* s) { safeDowncast<Dest>(s); };

template <class Dest, class Src>
concept HasReferenceDowncast = requires(Src& s) { safeDowncast<Dest>(s); };

// From a base to a class derived from it, adding qualifiers or keeping them.
static_assert(HasPointerDowncast<Derived*, Base>);
static_assert(HasPointerDowncast<Derived const*, Base>);
static_assert(HasPointerDowncast<Derived const*, Base const>);
static_assert(HasPointerDowncast<Derived const volatile*, Base volatile>);
static_assert(HasReferenceDowncast<Derived&, Base>);
static_assert(HasReferenceDowncast<Derived const&, Base>);
static_assert(HasReferenceDowncast<Derived const&, Base const>);

// One branch of a hierarchy that repeats its base is an ordinary downcast.
static_assert(HasPointerDowncast<Left*, Base>);
static_assert(HasReferenceDowncast<Right&, Base>);

// Removing a qualifier, in either form.
static_assert(!HasPointerDowncast<Derived*, Base const>);
static_assert(!HasPointerDowncast<Derived*, Base volatile>);
static_assert(!HasPointerDowncast<Derived const*, Base volatile>);
static_assert(!HasReferenceDowncast<Derived&, Base const>);
static_assert(!HasReferenceDowncast<Derived const&, Base volatile>);

// From a virtual base: a static_cast cannot do it.
static_assert(!HasPointerDowncast<VirtualDerived*, VirtualBase>);
static_assert(!HasReferenceDowncast<VirtualDerived&, VirtualBase>);

// To a class that has the base twice: the base is ambiguous.
static_assert(!HasPointerDowncast<Both*, Base>);
static_assert(!HasReferenceDowncast<Both&, Base>);

// In the wrong direction, or between classes that are not related that way.
static_assert(!HasPointerDowncast<Base*, Derived>);
static_assert(!HasReferenceDowncast<Base&, Derived>);
static_assert(!HasPointerDowncast<Sibling*, Derived>);
static_assert(!HasReferenceDowncast<Sibling&, Derived>);

// From a base without virtual functions, or one that is not public.
static_assert(!HasPointerDowncast<PlainDerived*, Plain>);
static_assert(!HasReferenceDowncast<PlainDerived&, Plain>);
static_assert(!HasPointerDowncast<Hidden*, Base>);
static_assert(!HasReferenceDowncast<Hidden&, Base>);

// The two forms do not stand in for each other.
static_assert(!HasPointerDowncast<Derived&, Base>);
static_assert(!HasReferenceDowncast<Derived*, Base>);

// The result is exactly the type that was asked for, and nothing throws.
static_assert(std::same_as<decltype(safeDowncast<Derived*>(std::declval<Base*>())), Derived*>);
static_assert(
    std::same_as<decltype(safeDowncast<Derived const*>(std::declval<Base*>())), Derived const*>);
static_assert(std::same_as<decltype(safeDowncast<Derived&>(std::declval<Base&>())), Derived&>);
static_assert(std::same_as<
              decltype(safeDowncast<Derived const&>(std::declval<Base const&>())),
              Derived const&>);
static_assert(noexcept(safeDowncast<Derived*>(std::declval<Base*>())));
static_assert(noexcept(safeDowncast<Derived&>(std::declval<Base&>())));

}  // namespace

//------------------------------------------------------------------------------

TEST(SafeCast, safe_cast_preserves_the_value)
{
    // The extremes of the source are the values a wrong classification loses.
    EXPECT_EQ(
        safeCast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()),
        std::int64_t{0xFFFF'FFFF});
    EXPECT_EQ(
        safeCast<std::int64_t>(std::numeric_limits<std::int32_t>::min()),
        std::int64_t{std::numeric_limits<std::int32_t>::min()});
    EXPECT_EQ(safeCast<std::int16_t>(std::numeric_limits<std::uint8_t>::max()), 255);
    EXPECT_EQ(safeCast<int>(true), 1);
    EXPECT_EQ(safeCast<int>(false), 0);
}

TEST(SafeCast, safe_cast_converts_to_and_from_enumerations)
{
    EXPECT_EQ(safeCast<Byte>(std::uint8_t{0xFF}), Byte::Max);
    EXPECT_EQ(safeCast<std::uint8_t>(Byte::Max), 0xFF);
    EXPECT_EQ(safeCast<std::uint32_t>(Byte::Max), 0xFFu);

    EXPECT_EQ(safeCast<Signed>(std::int8_t{1}), Signed::One);
    EXPECT_EQ(
        safeCast<std::int64_t>(Signed::Lowest),
        std::int64_t{std::numeric_limits<std::int32_t>::min()});
}

TEST(SafeCast, unsafe_cast_converts_like_static_cast)
{
    // Narrowing keeps the low bits.
    EXPECT_EQ(unsafeCast<std::uint8_t>(0x1234), 0x34);

    // A change of signedness keeps the bit pattern.
    EXPECT_EQ(unsafeCast<std::uint32_t>(std::int32_t{-1}), 0xFFFF'FFFFu);
    EXPECT_EQ(unsafeCast<std::int8_t>(std::uint8_t{0xFF}), -1);

    // Anything but zero is true.
    EXPECT_TRUE(unsafeCast<bool>(0x100));
    EXPECT_FALSE(unsafeCast<bool>(0));

    EXPECT_EQ(unsafeCast<Byte>(0x1FF), Byte::Max);
    EXPECT_EQ(unsafeCast<std::uint8_t>(Signed::Lowest), 0);
}

TEST(SafeCast, checked_cast_accepts_either_kind_of_conversion)
{
    // One that safeCast would also accept.
    EXPECT_EQ(checkedCast<std::int64_t>(std::int32_t{-5}), -5);

    // One that only unsafeCast would otherwise accept.
    EXPECT_EQ(checkedCast<std::uint8_t>(200), 200);
    EXPECT_EQ(checkedCast<std::int32_t>(std::uint32_t{7}), 7);

    EXPECT_EQ(checkedCast<Byte>(0xFF), Byte::Max);
    EXPECT_EQ(checkedCast<std::int8_t>(Signed::One), 1);
}

TEST(SafeCast, downcast_of_a_pointer)
{
    Derived derived;
    Base* const base = &derived;
    Base const* const constBase = &derived;

    EXPECT_EQ(safeDowncast<Derived*>(base), &derived);
    EXPECT_EQ(safeDowncast<Derived const*>(base), &derived);
    EXPECT_EQ(safeDowncast<Derived const*>(constBase), &derived);
}

TEST(SafeCast, downcast_of_a_null_pointer)
{
    Base* const none = nullptr;
    Base const* const constNone = nullptr;

    EXPECT_EQ(safeDowncast<Derived*>(none), nullptr);
    EXPECT_EQ(safeDowncast<Derived const*>(constNone), nullptr);
}

TEST(SafeCast, downcast_of_a_reference)
{
    Derived derived;
    Base& base = derived;
    Base const& constBase = derived;

    EXPECT_EQ(&safeDowncast<Derived&>(base), &derived);
    EXPECT_EQ(&safeDowncast<Derived const&>(base), &derived);
    EXPECT_EQ(&safeDowncast<Derived const&>(constBase), &derived);
}

TEST(SafeCast, downcast_within_the_right_branch_of_a_repeated_base)
{
    Both both;
    Left* const left = &both;
    Right* const right = &both;
    Base* const baseOfLeft = left;
    Base* const baseOfRight = right;

    // The two bases are different objects.
    ASSERT_NE(baseOfLeft, baseOfRight);

    EXPECT_EQ(safeDowncast<Left*>(baseOfLeft), left);
    EXPECT_EQ(safeDowncast<Right*>(baseOfRight), right);
    EXPECT_EQ(&safeDowncast<Left&>(*baseOfLeft), left);
    EXPECT_EQ(&safeDowncast<Right&>(*baseOfRight), right);
}

// The invalid downcasts below are undefined in a build where XRPL_ASSERT does
// not stop the program, so they are only attempted where it does, and then in
// a process of their own.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)

TEST(SafeCastDeathTest, invalid_downcasts_are_not_attempted_in_this_build)
{
    GTEST_SKIP() << "XRPL_ASSERT does not stop the program in this build";
}

#else

TEST(SafeCastDeathTest, downcast_to_the_other_branch_of_a_repeated_base)
{
    Both both;
    Left* const left = &both;
    Right* const right = &both;
    Base* const baseOfLeft = left;
    Base* const baseOfRight = right;

    // The object does have a Left and a Right, so a dynamic_cast finds one from
    // the base of the other. A static_cast from that base is still invalid, and
    // that is what the check has to catch.
    ASSERT_EQ(dynamic_cast<Left*>(baseOfRight), left);
    ASSERT_EQ(dynamic_cast<Right*>(baseOfLeft), right);

    EXPECT_DEATH((void)safeDowncast<Left*>(baseOfRight), "valid downcast");
    EXPECT_DEATH((void)safeDowncast<Right*>(baseOfLeft), "valid downcast");
    EXPECT_DEATH((void)safeDowncast<Left&>(*baseOfRight), "valid downcast");
    EXPECT_DEATH((void)safeDowncast<Right&>(*baseOfLeft), "valid downcast");
}

TEST(SafeCastDeathTest, downcast_to_a_class_the_object_is_not)
{
    Sibling sibling;
    Base* const base = &sibling;

    EXPECT_DEATH((void)safeDowncast<Derived*>(base), "valid downcast");
    EXPECT_DEATH((void)safeDowncast<Derived&>(*base), "valid downcast");

    // The base on its own is not a Derived either.
    Base plainBase;
    Base* const onlyBase = &plainBase;

    EXPECT_DEATH((void)safeDowncast<Derived*>(onlyBase), "valid downcast");
}

#endif
