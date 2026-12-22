#include <xrpl/beast/hash/hash_append.h>

#include <boost/endian/conversion.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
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
        auto const* first = static_cast<std::uint8_t const*>(data);
        bytes.insert(bytes.end(), first, first + size);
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
    NativeHasher h;
    hash_append(h, kWords);
    EXPECT_EQ(h.updates, std::vector<std::size_t>{sizeof(kWords)});

    NativeHasher elements;
    hash_append(elements, kWords[0], kWords[1]);
    EXPECT_EQ(h.bytes, elements.bytes);
}

TEST(HashAppendTest, integer_array_in_reversed_order_is_one_update_for_each_element)
{
    ReversedHasher h;
    hash_append(h, kWords);
    EXPECT_EQ(h.updates, (std::vector<std::size_t>{sizeof(kWords[0]), sizeof(kWords[1])}));

    // Each element has its bytes in the order that the hasher asks for.
    std::vector<std::uint8_t> expected;
    for (auto const word : kWords)
    {
        auto const swapped = boost::endian::endian_reverse(word);
        auto const* first = reinterpret_cast<std::uint8_t const*>(&swapped);
        expected.insert(expected.end(), first, first + sizeof(swapped));
    }
    EXPECT_EQ(h.bytes, expected);
}

}  // namespace beast
