#pragma once

#include <boost/container/flat_set.hpp>
#include <boost/endian/conversion.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace beast {

namespace detail {

/**
 * @brief Reverse the order of the bytes of a value.
 *
 * @tparam T The type of the value.
 * @param t The value.
 */
template <class T>
inline void
reverseBytes(T& t)
{
    std::ranges::reverse(std::as_writable_bytes(std::span{std::addressof(t), 1}));
}

/**
 * @brief Reverse the order of the bytes of a value if the byte order of the hasher is not the
 * native order.
 *
 * @tparam Hasher The hasher type.
 * @tparam T The type of the value.
 * @param t The value.
 */
template <class Hasher, class T>
inline void
maybeReverseBytes(T& t)
{
    if constexpr (Hasher::kEndian != boost::endian::order::native)
        reverseBytes(t);
}

/**
 * @brief A type that can be the element type of a string literal.
 *
 * `signed char` and `unsigned char` are not such types: an array of them is a byte buffer.
 *
 * @tparam T The type, with or without cv-qualifiers.
 */
template <class T>
concept Character = std::same_as<std::remove_cv_t<T>, char> ||
    std::same_as<std::remove_cv_t<T>, wchar_t> || std::same_as<std::remove_cv_t<T>, char8_t> ||
    std::same_as<std::remove_cv_t<T>, char16_t> || std::same_as<std::remove_cv_t<T>, char32_t>;

}  // namespace detail

// IsUniquelyRepresented<T>

// A type T is contiguously hashable if for all combinations of two values of
// a type, say x and y, if x == y, then it must also be true that
// memcmp(addressof(x), addressof(y), sizeof(T)) == 0. I.e. if x == y,
// then x and y have the same bit pattern representation.

template <class T>
struct IsUniquelyRepresented
    : public std::integral_constant<
          bool,
          std::is_integral_v<T> || std::is_enum_v<T> || std::is_pointer_v<T>>
{
    explicit IsUniquelyRepresented() = default;
};

template <class T>
struct IsUniquelyRepresented<T const> : public IsUniquelyRepresented<T>
{
    explicit IsUniquelyRepresented() = default;
};

template <class T>
struct IsUniquelyRepresented<T volatile> : public IsUniquelyRepresented<T>
{
    explicit IsUniquelyRepresented() = default;
};

template <class T>
struct IsUniquelyRepresented<T const volatile> : public IsUniquelyRepresented<T>
{
    explicit IsUniquelyRepresented() = default;
};

// IsUniquelyRepresented<std::pair<T, U>>

template <class T, class U>
struct IsUniquelyRepresented<std::pair<T, U>>
    : public std::integral_constant<
          bool,
          IsUniquelyRepresented<T>::value && IsUniquelyRepresented<U>::value &&
              sizeof(T) + sizeof(U) == sizeof(std::pair<T, U>)>
{
    explicit IsUniquelyRepresented() = default;
};

// IsUniquelyRepresented<std::tuple<T...>>

template <class... T>
struct IsUniquelyRepresented<std::tuple<T...>>
    : public std::integral_constant<
          bool,
          std::conjunction_v<IsUniquelyRepresented<T>...> &&
              sizeof(std::tuple<T...>) == (sizeof(T) + ...)>
{
    explicit IsUniquelyRepresented() = default;
};

// IsUniquelyRepresented<T[N]>

template <class T, std::size_t N>
struct IsUniquelyRepresented<T[N]> : public IsUniquelyRepresented<T>
{
    explicit IsUniquelyRepresented() = default;
};

// IsUniquelyRepresented<std::array<T, N>>

template <class T, std::size_t N>
struct IsUniquelyRepresented<std::array<T, N>>
    : public std::integral_constant<
          bool,
          IsUniquelyRepresented<T>::value && sizeof(T) * N == sizeof(std::array<T, N>)>
{
    explicit IsUniquelyRepresented() = default;
};

/**
 * Metafunction returning `true` if the type can be hashed in one call.
 *
 * For `IsContiguouslyHashable<T>::value` to be true, then for every
 * combination of possible values of `T` held in `x` and `y`,
 * if `x == y`, then it must be true that `memcmp(&x, &y, sizeof(T))`
 * return 0; i.e. that `x` and `y` are represented by the same bit pattern.
 *
 * For example:  A two's complement `int` should be contiguously hashable.
 * Every bit pattern produces a unique value that does not compare equal to
 * any other bit pattern's value.  A IEEE floating point should not be
 * contiguously hashable because -0. and 0. have different bit patterns,
 * though they compare equal.
 */
/** @{ */
template <class T, class HashAlgorithm>
struct IsContiguouslyHashable
    : public std::integral_constant<
          bool,
          IsUniquelyRepresented<T>::value &&
              (sizeof(T) == 1 || HashAlgorithm::kEndian == boost::endian::order::native)>
{
    explicit IsContiguouslyHashable() = default;
};

template <class T, std::size_t N, class HashAlgorithm>
struct IsContiguouslyHashable<T[N], HashAlgorithm>
    : public std::integral_constant<
          bool,
          IsUniquelyRepresented<T[N]>::value &&
              (sizeof(T) == 1 || HashAlgorithm::kEndian == boost::endian::order::native)>
{
    explicit IsContiguouslyHashable() = default;
};
/** @} */

//------------------------------------------------------------------------------

/**
 * Logically concatenate input data to a `Hasher`.
 *
 * Hasher requirements:
 *
 *     `X` is the type `Hasher`
 *     `h` is a value of type `x`
 *     `p` is a value convertible to `void const*`
 *     `n` is a value of type `std::size_t`, greater than zero
 *
 *     Expression:
 *         `h.append (p, n);`
 *     Throws:
 *         Never
 *     Effect:
 *         Adds the input data to the hasher state.
 *
 *     Expression:
 *         `static_cast<std::size_t>(j)`
 *     Throws:
 *         Never
 *     Effect:
 *         Returns the resulting hash of all the input data.
 */
/** @{ */

// scalars

template <class Hasher, class T>
inline void
hash_append(Hasher& h, T const& t) noexcept
    requires(IsContiguouslyHashable<T, Hasher>::value)
{
    // NOLINTNEXTLINE(bugprone-sizeof-expression)
    h(std::addressof(t), sizeof(t));
}

template <class Hasher, class T>
inline void
hash_append(Hasher& h, T t) noexcept
    requires(
        !IsContiguouslyHashable<T, Hasher>::value &&
        (std::is_integral_v<T> || std::is_pointer_v<T> || std::is_enum_v<T>))
{
    detail::reverseBytes(t);
    h(std::addressof(t), sizeof(t));
}

template <class Hasher, class T>
inline void
hash_append(Hasher& h, T t) noexcept
    requires(std::is_floating_point_v<T>)
{
    if (t == 0)
        t = 0;
    detail::maybeReverseBytes<Hasher>(t);
    h(&t, sizeof(t));
}

template <class Hasher>
inline void
hash_append(Hasher& h, std::nullptr_t) noexcept
{
    void const* p = nullptr;
    detail::maybeReverseBytes<Hasher>(p);
    h(&p, sizeof(p));
}

// Forward declarations for ADL purposes

template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, T (&a)[N]) noexcept
    requires(!IsContiguouslyHashable<T, Hasher>::value && !detail::Character<T>);

template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, T (&a)[N]) noexcept
    requires(IsContiguouslyHashable<T, Hasher>::value && !detail::Character<T>);

// Deleted, because a string literal is an array of characters, and as an array it does not hash as
// the string with the same text. Pass a string view for text, or an array of bytes.
template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, T (&a)[N]) noexcept
    requires(detail::Character<T>)
= delete;

template <class Hasher, class CharT, class Traits>
void
hash_append(Hasher& h, std::basic_string_view<CharT, Traits> s) noexcept
    requires(!IsContiguouslyHashable<CharT, Hasher>::value);

template <class Hasher, class CharT, class Traits>
void
hash_append(Hasher& h, std::basic_string_view<CharT, Traits> s) noexcept
    requires(IsContiguouslyHashable<CharT, Hasher>::value);

template <class Hasher, class CharT, class Traits, class Alloc>
void
hash_append(Hasher& h, std::basic_string<CharT, Traits, Alloc> const& s) noexcept;

template <class Hasher, class T, class U>
void
hash_append(Hasher& h, std::pair<T, U> const& p) noexcept
    requires(!IsContiguouslyHashable<std::pair<T, U>, Hasher>::value);

template <class Hasher, class T, class Alloc>
void
hash_append(Hasher& h, std::vector<T, Alloc> const& v) noexcept
    requires(!IsContiguouslyHashable<T, Hasher>::value);

template <class Hasher, class T, class Alloc>
void
hash_append(Hasher& h, std::vector<T, Alloc> const& v) noexcept
    requires(IsContiguouslyHashable<T, Hasher>::value);

template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, std::array<T, N> const& a) noexcept
    requires(!IsContiguouslyHashable<std::array<T, N>, Hasher>::value);

template <class Hasher, class... T>
void
hash_append(Hasher& h, std::tuple<T...> const& t) noexcept
    requires(!IsContiguouslyHashable<std::tuple<T...>, Hasher>::value);

template <class Hasher, class Key, class T, class Hash, class Pred, class Alloc>
void
hash_append(Hasher& h, std::unordered_map<Key, T, Hash, Pred, Alloc> const& m);

template <class Hasher, class Key, class Hash, class Pred, class Alloc>
void
hash_append(Hasher& h, std::unordered_set<Key, Hash, Pred, Alloc> const& s);

template <class Hasher, class Key, class Compare, class Alloc>
void
hash_append(Hasher& h, boost::container::flat_set<Key, Compare, Alloc> const& v) noexcept
    requires(!IsContiguouslyHashable<Key, Hasher>::value);
template <class Hasher, class Key, class Compare, class Alloc>
void
hash_append(Hasher& h, boost::container::flat_set<Key, Compare, Alloc> const& v) noexcept
    requires(IsContiguouslyHashable<Key, Hasher>::value);
template <class Hasher, class T0, class T1, class... T>
void
hash_append(Hasher& h, T0 const& t0, T1 const& t1, T const&... t) noexcept;

// c-array

/**
 * @brief Append an array to a hasher, one element at a time.
 *
 * @tparam Hasher The hasher type.
 * @tparam T The element type. It is not a character type.
 * @tparam N The number of elements.
 * @param h The hasher.
 * @param a The array.
 */
template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, T (&a)[N]) noexcept
    requires(!IsContiguouslyHashable<T, Hasher>::value && !detail::Character<T>)
{
    for (auto const& t : a)
        hash_append(h, t);
}

/**
 * @brief Append an array of contiguously hashable elements to a hasher, in one update.
 *
 * Without this overload, the scalar overload for pointers is as good a match for an array as the
 * scalar overload for contiguously hashable types, and the call is ambiguous.
 *
 * @tparam Hasher The hasher type.
 * @tparam T The element type. It is not a character type.
 * @tparam N The number of elements.
 * @param h The hasher.
 * @param a The array.
 */
template <class Hasher, class T, std::size_t N>
inline void
hash_append(Hasher& h, T (&a)[N]) noexcept
    requires(IsContiguouslyHashable<T, Hasher>::value && !detail::Character<T>)
{
    h(std::addressof(a), sizeof(a));
}

/**
 * @brief Append the characters of a string view to a hasher, one at a time, and then its size.
 *
 * @tparam Hasher The hasher type.
 * @tparam CharT The character type.
 * @tparam Traits The character traits.
 * @param h The hasher.
 * @param s The string view.
 */
template <class Hasher, class CharT, class Traits>
inline void
hash_append(Hasher& h, std::basic_string_view<CharT, Traits> s) noexcept
    requires(!IsContiguouslyHashable<CharT, Hasher>::value)
{
    for (auto c : s)
        hash_append(h, c);
    hash_append(h, s.size());
}

/**
 * @brief Append the characters of a string view to a hasher, in one update, and then its size.
 *
 * An empty string view gives no update for the characters.
 *
 * @tparam Hasher The hasher type.
 * @tparam CharT The character type.
 * @tparam Traits The character traits.
 * @param h The hasher.
 * @param s The string view.
 */
template <class Hasher, class CharT, class Traits>
inline void
hash_append(Hasher& h, std::basic_string_view<CharT, Traits> s) noexcept
    requires(IsContiguouslyHashable<CharT, Hasher>::value)
{
    // The data pointer of an empty string view can be null.
    if (!s.empty())
        h(s.data(), s.size() * sizeof(CharT));
    hash_append(h, s.size());
}

/**
 * @brief Append a string to a hasher, as the string view of the same characters.
 *
 * @tparam Hasher The hasher type.
 * @tparam CharT The character type.
 * @tparam Traits The character traits.
 * @tparam Alloc The allocator.
 * @param h The hasher.
 * @param s The string.
 */
template <class Hasher, class CharT, class Traits, class Alloc>
inline void
hash_append(Hasher& h, std::basic_string<CharT, Traits, Alloc> const& s) noexcept
{
    hash_append(h, std::basic_string_view<CharT, Traits>{s});
}

// pair

template <class Hasher, class T, class U>
inline void
hash_append(Hasher& h, std::pair<T, U> const& p) noexcept
    requires(!IsContiguouslyHashable<std::pair<T, U>, Hasher>::value)
{
    hash_append(h, p.first, p.second);
}

// vector

template <class Hasher, class T, class Alloc>
inline void
hash_append(Hasher& h, std::vector<T, Alloc> const& v) noexcept
    requires(!IsContiguouslyHashable<T, Hasher>::value)
{
    for (auto const& t : v)
        hash_append(h, t);
    hash_append(h, v.size());
}

template <class Hasher, class T, class Alloc>
inline void
hash_append(Hasher& h, std::vector<T, Alloc> const& v) noexcept
    requires(IsContiguouslyHashable<T, Hasher>::value)
{
    h(v.data(), v.size() * sizeof(T));
    hash_append(h, v.size());
}

// array

template <class Hasher, class T, std::size_t N>
void
hash_append(Hasher& h, std::array<T, N> const& a) noexcept
    requires(!IsContiguouslyHashable<std::array<T, N>, Hasher>::value)
{
    for (auto const& t : a)
        hash_append(h, t);
}

/**
 * @brief Append the keys of a flat set to a hasher, one at a time.
 *
 * @tparam Hasher The hasher type.
 * @tparam Key The key type.
 * @tparam Compare The comparison of the keys.
 * @tparam Alloc The allocator, or the container that holds the keys.
 * @param h The hasher.
 * @param v The flat set.
 */
template <class Hasher, class Key, class Compare, class Alloc>
void
hash_append(Hasher& h, boost::container::flat_set<Key, Compare, Alloc> const& v) noexcept
    requires(!IsContiguouslyHashable<Key, Hasher>::value)
{
    for (auto const& t : v)
        hash_append(h, t);
}

/**
 * @brief Append the keys of a flat set to a hasher, in one update.
 *
 * @tparam Hasher The hasher type.
 * @tparam Key The key type.
 * @tparam Compare The comparison of the keys.
 * @tparam Alloc The allocator, or the container that holds the keys.
 * @param h The hasher.
 * @param v The flat set.
 */
template <class Hasher, class Key, class Compare, class Alloc>
void
hash_append(Hasher& h, boost::container::flat_set<Key, Compare, Alloc> const& v) noexcept
    requires(IsContiguouslyHashable<Key, Hasher>::value)
{
    h(v.sequence().data(), v.size() * sizeof(Key));
}

// tuple

template <class Hasher, class... T>
inline void
hash_append(Hasher& h, std::tuple<T...> const& t) noexcept
    requires(!IsContiguouslyHashable<std::tuple<T...>, Hasher>::value)
{
    std::apply([&h](auto const&... item) { (hash_append(h, item), ...); }, t);
}

// shared_ptr

template <class Hasher, class T>
inline void
hash_append(Hasher& h, std::shared_ptr<T> const& p) noexcept
{
    hash_append(h, p.get());
}

// chrono

template <class Hasher, class Rep, class Period>
inline void
hash_append(Hasher& h, std::chrono::duration<Rep, Period> const& d) noexcept
{
    hash_append(h, d.count());
}

template <class Hasher, class Clock, class Duration>
inline void
hash_append(Hasher& h, std::chrono::time_point<Clock, Duration> const& tp) noexcept
{
    hash_append(h, tp.time_since_epoch());
}

// variadic

template <class Hasher, class T0, class T1, class... T>
inline void
hash_append(Hasher& h, T0 const& t0, T1 const& t1, T const&... t) noexcept
{
    hash_append(h, t0);
    hash_append(h, t1, t...);
}

// error_code

template <class HashAlgorithm>
inline void
hash_append(HashAlgorithm& h, std::error_code const& ec)
{
    hash_append(h, ec.value(), &ec.category());
}

}  // namespace beast
