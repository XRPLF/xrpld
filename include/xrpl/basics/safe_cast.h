#pragma once

#include <xrpl/beast/utility/instrumentation.h>  // IWYU pragma: keep

#include <concepts>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

namespace xrpl {

namespace detail {

/**
 * An integer type that the cast helpers accept.
 *
 * Any integral type that is no wider than @c std::intmax_t. A wider type
 * cannot have its bounds widened to a standard integer type, which is how
 * @ref SafeToCast compares ranges, so none of the helpers accept one. Use
 * a plain static_cast for those.
 */
template <typename T>
concept SupportedIntegral = std::is_integral_v<T> && sizeof(T) <= sizeof(std::intmax_t);

}  // namespace detail

/**
 * Every value of @p Src can be represented by @p Dest.
 *
 * Given two integral types, the cast is safe when the destination can
 * hold every possible value of the source.
 *
 * Comparing the bounds requires care: we use @c std::cmp_less_equal and
 * @c std::cmp_greater_equal; the plain relational operators would apply
 * arithmetic conversions, resulting in incorrect results when comparing
 * across signedness.
 *
 * Because @c std::cmp_* requires standard signed or unsigned integer
 * arguments, which excludes character types and bool, we first widen
 * all type bounds to the maximum-width integer type while preserving
 * signedness.
 *
 * @note The bounds are only compared for types that are no wider than
 *       @c std::intmax_t. The conjunction stops at the first operand
 *       that is not satisfied, so the comparison is never evaluated
 *       for a wider type.
 */
template <typename Src, typename Dest>
concept SafeToCast =
    detail::SupportedIntegral<Src> && detail::SupportedIntegral<Dest> && [] consteval {
        using WideSrc = std::conditional_t<std::is_signed_v<Src>, std::intmax_t, std::uintmax_t>;
        using WideDest = std::conditional_t<std::is_signed_v<Dest>, std::intmax_t, std::uintmax_t>;

        // SupportedIntegral guarantees this before the lambda is evaluated.
        // Widening a larger type would wrap its bounds and give the wrong
        // answer, so fail loudly if that guarantee is ever removed.
        static_assert(sizeof(Src) <= sizeof(WideSrc) && sizeof(Dest) <= sizeof(WideDest));

        return std::cmp_less_equal(
                   static_cast<WideDest>(std::numeric_limits<Dest>::min()),
                   static_cast<WideSrc>(std::numeric_limits<Src>::min())) &&
            std::cmp_greater_equal(
                   static_cast<WideDest>(std::numeric_limits<Dest>::max()),
                   static_cast<WideSrc>(std::numeric_limits<Src>::max()));
    }();

/**
 * Compile-time-checked static_cast that rejects non-value preserving casts.
 *
 * @note There is deliberately no enum-to-enum overload, and no overload
 *       returning the underlying type of an enum. For the latter, use
 *       @c std::to_underlying.
 */
/** @{ */
template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
safeCast(Src s) noexcept
{
    static_assert(
        SafeToCast<Src, Dest>, "This cast is not value-preserving. Please use unsafeCast instead.");
    return static_cast<Dest>(s);
}

template <typename Dest, typename Src>
    requires(std::is_enum_v<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
safeCast(Src s) noexcept
{
    return static_cast<Dest>(safeCast<std::underlying_type_t<Dest>>(s));
}

template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && std::is_enum_v<Src>)
constexpr Dest
safeCast(Src s) noexcept
{
    return safeCast<Dest>(std::to_underlying(s));
}
/** @} */

/**
 * Integral-to-integral cast that is known to be narrowing or sign-erasing.
 *
 * This explicitly flags a conversion that can lose information for some
 * values of the source type, where the call site accepts that loss (or
 * truncation is the intended behavior).
 *
 * The compile-time check ensures the cast remains "unsafe": if the types
 * involved later change such that the conversion becomes inherently
 * value-preserving, the static assertion fires with instructions to
 * migrate the call site to @ref safeCast.
 *
 * If the conversion's safety depends on a runtime precondition rather
 * than on the types, or varies across instantiations of generic code,
 * use @ref checkedCast instead.
 */
/** @{ */
template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
unsafeCast(Src s) noexcept
{
    static_assert(
        !SafeToCast<Src, Dest>, "This cast is value-preserving. Please use safeCast instead.");
    return static_cast<Dest>(s);
}

template <typename Dest, typename Src>
    requires(std::is_enum_v<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
unsafeCast(Src s) noexcept
{
    return static_cast<Dest>(unsafeCast<std::underlying_type_t<Dest>>(s));
}

template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && std::is_enum_v<Src>)
constexpr Dest
unsafeCast(Src s) noexcept
{
    return unsafeCast<Dest>(std::to_underlying(s));
}
/** @} */

/**
 * Integral-to-integral cast when the caller has performed a bounds check.
 *
 * This documents that a runtime precondition or external invariant, which
 * is not necessarily visible to the compiler, guarantees that the requested
 * conversion is value-preserving for the values that can actually occur.
 *
 * This is primarily meant for generic code, where the same expression may
 * be value-preserving for one instantiation but not for another, making
 * both @ref safeCast and @ref unsafeCast unusable.
 *
 * Unlike @ref safeCast and @ref unsafeCast, this imposes no static check
 * on the type relationship: the caller's claim is about runtime values,
 * not about types.
 */
/** @{ */
template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
checkedCast(Src s) noexcept
{
    return static_cast<Dest>(s);
}

template <typename Dest, typename Src>
    requires(std::is_enum_v<Dest> && detail::SupportedIntegral<Src>)
constexpr Dest
checkedCast(Src s) noexcept
{
    return static_cast<Dest>(checkedCast<std::underlying_type_t<Dest>>(s));
}

template <typename Dest, typename Src>
    requires(detail::SupportedIntegral<Dest> && std::is_enum_v<Src>)
constexpr Dest
checkedCast(Src s) noexcept
{
    return checkedCast<Dest>(std::to_underlying(s));
}
/** @} */

namespace detail {

/**
 * A static_cast from `Base*` to `Derived*` is a well-formed downcast.
 *
 * Either type may be cv-qualified. Requiring the static_cast itself to be
 * well-formed rejects what std::derived_from alone lets through: casts from
 * a virtual base, and casts that drop cv-qualifiers.
 */
template <class Derived, class Base>
concept ValidDowncast = std::is_polymorphic_v<Base> && std::derived_from<Derived, Base> &&
    requires(Base* p) { static_cast<Derived*>(p); };

}  // namespace detail

/**
 * Downcast within a class hierarchy, verified in debug builds.
 *
 * Performs a static_cast down a hierarchy, but in debug builds verifies
 * that the object's dynamic type actually permits the downcast. Both build
 * modes execute the same conversion; debug builds merely add the check.
 *
 * The check is that dynamic_cast yields a pointer which converts back to
 * the original. A successful dynamic_cast is not enough: when the dynamic
 * type inherits from @p Src more than once, dynamic_cast can cross-cast to
 * a sibling of the subobject that was passed in, where static_cast is
 * undefined.
 *
 * The pointer form passes null through unchanged, as dynamic_cast does.
 *
 * @note The check requires @p Src to be polymorphic; in release builds
 *       an invalid downcast is undefined behavior, exactly as with a
 *       bare static_cast.
 */
/** @{ */
template <class Dest, class Src>
    requires(std::is_pointer_v<Dest> && detail::ValidDowncast<std::remove_pointer_t<Dest>, Src>)
Dest
safeDowncast(Src* s) noexcept
{
    XRPL_ASSERT(dynamic_cast<Dest>(s) == s, "xrpl::safeDowncast : valid downcast");
    return static_cast<Dest>(s);  // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
}

template <class Dest, class Src>
    requires(
        std::is_lvalue_reference_v<Dest> &&
        detail::ValidDowncast<std::remove_reference_t<Dest>, Src>)
Dest
safeDowncast(Src& s) noexcept
{
    return *safeDowncast<std::add_pointer_t<std::remove_reference_t<Dest>>>(std::addressof(s));
}
/** @} */

}  // namespace xrpl
