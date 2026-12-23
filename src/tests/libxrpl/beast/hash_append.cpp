#include <xrpl/beast/hash/hash_append.h>

#include <boost/container/flat_set.hpp>
#include <boost/endian/conversion.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace beast {
namespace {

/**
 * @brief A hasher that records the size of each update and all bytes.
 *
 * @tparam Order The byte order that the hasher asks for.
 */
template <boost::endian::order Order>
struct RecordingHasher
{
    static constexpr auto kEndian = Order;

    std::vector<std::size_t> updates;
    std::vector<std::uint8_t> bytes;

    /**
     * @brief Record one update.
     *
     * @param data The bytes of the update.
     * @param size The number of bytes.
     */
    void
    operator()(void const* data, std::size_t size) noexcept
    {
        updates.push_back(size);
        bytes.append_range(std::span{static_cast<std::uint8_t const*>(data), size});
    }
};

using NativeHasher = RecordingHasher<boost::endian::order::native>;

// The byte order that is not the order of this machine. Integers are not contiguously hashable
// for this hasher.
using ReversedHasher = RecordingHasher<
    boost::endian::order::native == boost::endian::order::little ? boost::endian::order::big
                                                                 : boost::endian::order::little>;

constexpr std::uint8_t kBytes[4] = {0x01, 0x02, 0x03, 0x04};
constexpr std::uint32_t kWords[2] = {0x01020304, 0x05060708};

static_assert(IsContiguouslyHashable<std::uint8_t[4], NativeHasher>::value);
static_assert(IsContiguouslyHashable<std::uint8_t[4], ReversedHasher>::value);
static_assert(IsContiguouslyHashable<std::uint32_t[2], NativeHasher>::value);
static_assert(!IsContiguouslyHashable<std::uint32_t[2], ReversedHasher>::value);

/**
 * @brief Whether `hash_append` accepts a value of type `T` for the hasher.
 *
 * @tparam Hasher The hasher type.
 * @tparam T The type of the value, as an lvalue.
 */
template <class Hasher, class T>
concept CanAppend = requires(Hasher& hasher, T& value) { hash_append(hasher, value); };

// An array of characters does not compile, with or without `const`. A string literal is such an
// array.
static_assert(!CanAppend<NativeHasher, decltype("abc")>);
static_assert(!CanAppend<NativeHasher, decltype(L"abc")>);
static_assert(!CanAppend<NativeHasher, decltype(u8"abc")>);
static_assert(!CanAppend<NativeHasher, decltype(u"abc")>);
static_assert(!CanAppend<NativeHasher, decltype(U"abc")>);
static_assert(!CanAppend<NativeHasher, char[4]>);
static_assert(!CanAppend<ReversedHasher, decltype("abc")>);
static_assert(!CanAppend<ReversedHasher, decltype(L"abc")>);
static_assert(!CanAppend<ReversedHasher, decltype(u8"abc")>);
static_assert(!CanAppend<ReversedHasher, decltype(u"abc")>);
static_assert(!CanAppend<ReversedHasher, decltype(U"abc")>);
static_assert(!CanAppend<ReversedHasher, char[4]>);

// An array of bytes compiles.
static_assert(CanAppend<NativeHasher, unsigned char const[4]>);
static_assert(CanAppend<NativeHasher, signed char const[4]>);
static_assert(CanAppend<NativeHasher, std::byte const[4]>);
static_assert(CanAppend<ReversedHasher, unsigned char const[4]>);
static_assert(CanAppend<ReversedHasher, signed char const[4]>);
static_assert(CanAppend<ReversedHasher, std::byte const[4]>);

/**
 * @brief Give the bytes of a value in the native byte order.
 *
 * @tparam T The type of the value.
 * @param value The value.
 * @return The bytes, as they are in memory.
 */
template <class T>
std::vector<std::uint8_t>
bytesOf(T const& value)
{
    auto const bytes = std::bit_cast<std::array<std::uint8_t, sizeof(T)>>(value);
    return {bytes.begin(), bytes.end()};
}

/**
 * @brief Give the bytes of a value in the reverse of the native byte order.
 *
 * @tparam T The type of the value.
 * @param value The value.
 * @return The bytes, the last byte of the value first.
 */
template <class T>
std::vector<std::uint8_t>
reversedBytes(T const& value)
{
    auto bytes = bytesOf(value);
    std::ranges::reverse(bytes);
    return bytes;
}

/**
 * @brief Check that a string view and the string of the same characters give the same updates.
 *
 * @tparam Hasher The hasher type.
 * @tparam CharT The character type.
 * @param text The characters.
 * @return The hasher that received the string view.
 */
template <class Hasher, class CharT>
Hasher
appendViewAndString(std::basic_string_view<CharT> text)
{
    Hasher view;
    hash_append(view, text);

    Hasher string;
    hash_append(string, std::basic_string<CharT>{text});

    EXPECT_EQ(view.updates, string.updates);
    EXPECT_EQ(view.bytes, string.bytes);
    return view;
}

}  // namespace

TEST(HashAppendTest, byte_array_is_one_update_for_each_byte_order)
{
    std::vector<std::uint8_t> const expected(std::begin(kBytes), std::end(kBytes));

    NativeHasher native;
    hash_append(native, kBytes);
    EXPECT_EQ(native.updates, std::vector<std::size_t>{sizeof(kBytes)});
    EXPECT_EQ(native.bytes, expected);

    ReversedHasher reversed;
    hash_append(reversed, kBytes);
    EXPECT_EQ(reversed.updates, std::vector<std::size_t>{sizeof(kBytes)});
    EXPECT_EQ(reversed.bytes, expected);
}

TEST(HashAppendTest, integer_array_in_native_order_is_one_update)
{
    NativeHasher hasher;
    hash_append(hasher, kWords);
    EXPECT_EQ(hasher.updates, std::vector<std::size_t>{sizeof(kWords)});

    NativeHasher elements;
    hash_append(elements, kWords[0], kWords[1]);
    EXPECT_EQ(hasher.bytes, elements.bytes);
}

TEST(HashAppendTest, integer_array_in_reversed_order_is_one_update_for_each_element)
{
    ReversedHasher hasher;
    hash_append(hasher, kWords);
    EXPECT_EQ(hasher.updates, (std::vector<std::size_t>{sizeof(kWords[0]), sizeof(kWords[1])}));

    // Each element has its bytes in the order that the hasher asks for.
    std::vector<std::uint8_t> expected;
    for (auto const word : kWords)
    {
        auto const swapped = boost::endian::endian_reverse(word);
        expected.append_range(bytesOf(swapped));
    }
    EXPECT_EQ(hasher.bytes, expected);
}

TEST(HashAppendTest, string_view_of_bytes_is_the_characters_and_then_the_size)
{
    using namespace std::string_view_literals;

    // The text has a null character in it. The view has no terminating null character.
    auto const text = "a\0c"sv;
    std::vector<std::uint8_t> const characters{'a', 0, 'c'};
    auto const size = text.size();

    auto const native = appendViewAndString<NativeHasher, char>(text);
    EXPECT_EQ(native.updates, (std::vector<std::size_t>{text.size(), sizeof(size)}));
    auto expected = characters;
    expected.append_range(bytesOf(size));
    EXPECT_EQ(native.bytes, expected);

    auto const reversed = appendViewAndString<ReversedHasher, char>(text);
    EXPECT_EQ(reversed.updates, (std::vector<std::size_t>{text.size(), sizeof(size)}));
    expected = characters;
    expected.append_range(reversedBytes(size));
    EXPECT_EQ(reversed.bytes, expected);
}

TEST(HashAppendTest, string_view_of_wide_characters_is_the_same_as_the_string)
{
    using namespace std::string_view_literals;

    auto const text = u"abc"sv;

    // One update for the characters and one for the size.
    auto const native = appendViewAndString<NativeHasher, char16_t>(text);
    EXPECT_EQ(
        native.updates,
        (std::vector<std::size_t>{text.size() * sizeof(char16_t), sizeof(std::size_t)}));

    // One update for each character, with its bytes swapped, and one for the size.
    auto const reversed = appendViewAndString<ReversedHasher, char16_t>(text);
    EXPECT_EQ(
        reversed.updates,
        (std::vector<std::size_t>{
            sizeof(char16_t), sizeof(char16_t), sizeof(char16_t), sizeof(std::size_t)}));
    std::vector<std::uint8_t> expected;
    for (auto const character : text)
        expected.append_range(reversedBytes(character));
    expected.append_range(reversedBytes(text.size()));
    EXPECT_EQ(reversed.bytes, expected);
}

TEST(HashAppendTest, empty_string_view_is_only_the_size)
{
    // The data pointer of a default-constructed string view is null.
    std::string_view const text;
    ASSERT_EQ(text.data(), nullptr);
    std::vector<std::size_t> const sizeOnly{sizeof(std::size_t)};
    std::vector<std::uint8_t> const zeroSize(sizeof(std::size_t), 0);

    auto const native = appendViewAndString<NativeHasher, char>(text);
    EXPECT_EQ(native.updates, sizeOnly);
    EXPECT_EQ(native.bytes, zeroSize);

    auto const reversed = appendViewAndString<ReversedHasher, char>(text);
    EXPECT_EQ(reversed.updates, sizeOnly);
    EXPECT_EQ(reversed.bytes, zeroSize);

    auto const wide = appendViewAndString<NativeHasher, char16_t>(std::u16string_view{});
    EXPECT_EQ(wide.updates, sizeOnly);
    EXPECT_EQ(wide.bytes, zeroSize);
}

TEST(HashAppendTest, floating_point_has_the_byte_order_of_the_hasher)
{
    double const value = 1.5;

    NativeHasher native;
    hash_append(native, value);
    EXPECT_EQ(native.updates, std::vector<std::size_t>{sizeof(value)});
    auto reversedNative = native.bytes;
    std::ranges::reverse(reversedNative);
    EXPECT_EQ(reversedNative, reversedBytes(value));

    ReversedHasher reversed;
    hash_append(reversed, value);
    EXPECT_EQ(reversed.updates, std::vector<std::size_t>{sizeof(value)});
    EXPECT_EQ(reversed.bytes, reversedBytes(value));
}

TEST(HashAppendTest, null_pointer_is_one_update_for_each_byte_order)
{
    std::vector<std::uint8_t> const expected(sizeof(void const*), 0);

    NativeHasher native;
    hash_append(native, nullptr);
    EXPECT_EQ(native.updates, std::vector<std::size_t>{sizeof(void const*)});
    EXPECT_EQ(native.bytes, expected);

    ReversedHasher reversed;
    hash_append(reversed, nullptr);
    EXPECT_EQ(reversed.updates, std::vector<std::size_t>{sizeof(void const*)});
    EXPECT_EQ(reversed.bytes, expected);
}

TEST(HashAppendTest, flat_set_in_native_order_is_one_update)
{
    boost::container::flat_set<std::uint32_t> const keys{0x05060708, 0x01020304};

    NativeHasher hasher;
    hash_append(hasher, keys);
    EXPECT_EQ(hasher.updates, std::vector<std::size_t>{keys.size() * sizeof(std::uint32_t)});

    // The keys are in the order of the set.
    auto expected = bytesOf(std::uint32_t{0x01020304});
    expected.append_range(bytesOf(std::uint32_t{0x05060708}));
    EXPECT_EQ(hasher.bytes, expected);
}

TEST(HashAppendTest, flat_set_in_reversed_order_is_one_update_for_each_key)
{
    boost::container::flat_set<std::uint32_t> const keys{0x05060708, 0x01020304};

    ReversedHasher hasher;
    hash_append(hasher, keys);
    EXPECT_EQ(
        hasher.updates, (std::vector<std::size_t>{sizeof(std::uint32_t), sizeof(std::uint32_t)}));

    auto expected = reversedBytes(std::uint32_t{0x01020304});
    expected.append_range(reversedBytes(std::uint32_t{0x05060708}));
    EXPECT_EQ(hasher.bytes, expected);
}

TEST(HashAppendTest, flat_set_of_bytes_is_one_update_for_each_byte_order)
{
    boost::container::flat_set<std::uint8_t> const keys{3, 1, 2};
    std::vector<std::uint8_t> const expected{1, 2, 3};

    NativeHasher native;
    hash_append(native, keys);
    EXPECT_EQ(native.updates, std::vector<std::size_t>{keys.size()});
    EXPECT_EQ(native.bytes, expected);

    ReversedHasher reversed;
    hash_append(reversed, keys);
    EXPECT_EQ(reversed.updates, std::vector<std::size_t>{keys.size()});
    EXPECT_EQ(reversed.bytes, expected);
}

}  // namespace beast
