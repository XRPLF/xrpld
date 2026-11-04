#include <xrpl/nodestore/detail/KeyFilter.h>

#include <xrpl/basics/base_uint.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace xrpl::node_store {

namespace {

// Bit i for a key: the little-endian word of key bytes [4i, 4i + 4), masked to 27 bits.
std::uint32_t
probe(uint256 const& key, std::size_t i)
{
    auto const* const p = key.data() + (4 * i);
    auto const word = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    return word & static_cast<std::uint32_t>(KeyFilter::kBits - 1);
}

}  // namespace

KeyFilter::KeyFilter() : words_(std::make_unique<std::atomic<std::uint64_t>[]>(kWords))
{
}

void
KeyFilter::insert(uint256 const& key)
{
    for (std::size_t i = 0; i < kProbes; ++i)
    {
        auto const bit = probe(key, i);
        words_[bit / 64].fetch_or(std::uint64_t{1} << (bit % 64), std::memory_order_release);
    }
}

bool
KeyFilter::mayContain(uint256 const& key) const
{
    for (std::size_t i = 0; i < kProbes; ++i)
    {
        auto const bit = probe(key, i);
        if ((words_[bit / 64].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit % 64))) ==
            0)
            return false;
    }
    return true;
}

}  // namespace xrpl::node_store
