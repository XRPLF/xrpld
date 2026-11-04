#pragma once

#include <xrpl/basics/base_uint.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace xrpl::node_store {

/**
 * A fixed-size Bloom filter over node store keys, with no false negatives.
 *
 * Node keys are SHA-512Half digests, so the filter takes its four bit
 * positions from the key's own bytes instead of hashing it: bit i, for i in
 * 0..3, is the little-endian 32-bit word of key bytes [4i, 4i + 4) masked to
 * 27 bits. The 2^27 bits take 16 MiB.
 *
 * @note insert() and mayContain() can be called concurrently.
 */
class KeyFilter
{
public:
    static constexpr std::size_t kBits = std::size_t{1} << 27;
    static constexpr std::size_t kWords = kBits / 64;
    static constexpr std::size_t kProbes = 4;

    KeyFilter();

    KeyFilter(KeyFilter const&) = delete;
    KeyFilter&
    operator=(KeyFilter const&) = delete;

    /**
     * Record a key; mayContain() returns true for it from then on.
     */
    void
    insert(uint256 const& key);

    /**
     * Whether the key may have been inserted; false means it never was.
     */
    [[nodiscard]] bool
    mayContain(uint256 const& key) const;

private:
    std::unique_ptr<std::atomic<std::uint64_t>[]> words_;
};

}  // namespace xrpl::node_store
