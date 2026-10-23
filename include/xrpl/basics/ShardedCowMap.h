#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <utility>

namespace xrpl {

/**
 * Ordered map whose copies share storage until one of them writes.
 *
 * The keys are split into 2^ShardBits shards by their top ShardBits bits, and
 * each shard is a `std::map` held by `std::shared_ptr`. The shard pointers live
 * in one table, itself held by `std::shared_ptr`, so copying the map copies one
 * pointer. A write clones the table if another copy holds it, then clones the
 * shard holding the key if another table holds it; every other shard stays
 * shared.
 *
 * `Key` must be a byte sequence of at least two bytes (`data()`, `size()`)
 * whose `operator<` is lexicographic on unsigned bytes, as `BaseUInt` is. Then
 * every key of shard i sorts before every key of shard i + 1, so iteration,
 * `find`, `lower_bound` and `upper_bound` give the results and the order of a
 * single `std::map` holding the same keys.
 *
 * Thread safety: copies that share storage may be used from different threads
 * at once, any number of readers per copy or one writer per copy, because a
 * write never changes a table or shard that another copy can reach.
 *
 * Iterators: a `const_iterator` stays valid while the copy it came from lives
 * and its element is not erased, and keeps walking the shard it is in even if
 * that copy later writes to the shard. The `iterator` returned by `try_emplace`
 * and `insert_or_assign` gives write access to one element and cannot be
 * advanced; copying the map ends its use for writing.
 */
template <class Key, class T, std::size_t ShardBits = 12>
class ShardedCowMap
{
    static_assert(ShardBits > 0 && ShardBits <= 16, "ShardBits must be in [1, 16]");

public:
    using key_type = Key;
    using mapped_type = T;
    using value_type = std::pair<Key const, T>;
    using size_type = std::size_t;
    using shard_type = std::map<Key, T, std::less<>>;

    static constexpr std::size_t kShardCount = std::size_t{1} << ShardBits;

private:
    static constexpr std::size_t kWordBits = 64;
    static constexpr std::size_t kWords = (kShardCount + kWordBits - 1) / kWordBits;

    struct Table
    {
        // Bit i set means shard i holds at least one key.
        std::array<std::uint64_t, kWords> occupied{};
        std::array<std::shared_ptr<shard_type>, kShardCount> shards{};
    };

    std::shared_ptr<Table> table_;
    size_type size_ = 0;

    static std::size_t
    nextOccupied(Table const& table, std::size_t from)
    {
        while (from < kShardCount)
        {
            auto const word = from / kWordBits;
            auto const bits = table.occupied[word] >> (from % kWordBits);
            if (bits != 0)
                return from + static_cast<std::size_t>(std::countr_zero(bits));
            from = (word + 1) * kWordBits;
        }
        return kShardCount;
    }

public:
    class const_iterator
    {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = ShardedCowMap::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = value_type const*;
        using reference = value_type const&;

        const_iterator() = default;

        reference
        operator*() const
        {
            return *it_;
        }

        pointer
        operator->() const
        {
            return &*it_;
        }

        const_iterator&
        operator++()
        {
            ++it_;
            if (it_ == end_)
                seek(index_ + 1);
            return *this;
        }

        const_iterator
        operator++(int)
        {
            auto const result = *this;
            ++*this;
            return result;
        }

        friend bool
        operator==(const_iterator const& lhs, const_iterator const& rhs)
        {
            return lhs.index_ == rhs.index_ && (lhs.index_ == kShardCount || lhs.it_ == rhs.it_);
        }

    private:
        friend class ShardedCowMap;

        Table const* table_ = nullptr;
        std::size_t index_ = kShardCount;
        typename shard_type::const_iterator it_{};
        // End of the shard being walked, kept so a later clone of that shard
        // does not end the walk early or late.
        typename shard_type::const_iterator end_{};

        const_iterator(
            Table const* table,
            std::size_t index,
            typename shard_type::const_iterator it)
            : table_(table), index_(index), it_(it), end_(table->shards[index]->end())
        {
        }

        // Positions on the first key of the first occupied shard at or after `from`.
        const_iterator(Table const* table, std::size_t from) : table_(table)
        {
            seek(from);
        }

        void
        seek(std::size_t from)
        {
            index_ = nextOccupied(*table_, from);
            if (index_ == kShardCount)
                return;
            auto const& shard = *table_->shards[index_];
            it_ = shard.begin();
            end_ = shard.end();
        }
    };

    /**
     * Write access to one element; it cannot be advanced.
     */
    class iterator
    {
    public:
        value_type&
        operator*() const
        {
            return *it_;
        }

        value_type*
        operator->() const
        {
            return &*it_;
        }

    private:
        friend class ShardedCowMap;

        std::size_t index_;
        typename shard_type::iterator it_;

        iterator(std::size_t index, typename shard_type::iterator it) : index_(index), it_(it)
        {
        }
    };

    ShardedCowMap() = default;
    ShardedCowMap(ShardedCowMap const&) = default;
    ShardedCowMap&
    operator=(ShardedCowMap const&) = default;

    ShardedCowMap(ShardedCowMap&& other) noexcept
        : table_(std::move(other.table_)), size_(std::exchange(other.size_, 0))
    {
    }

    ShardedCowMap&
    operator=(ShardedCowMap&& other) noexcept
    {
        if (this != &other)
        {
            table_ = std::move(other.table_);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    ~ShardedCowMap() = default;

    /**
     * The shard a key belongs to: its top ShardBits bits.
     */
    static std::size_t
    shardOf(Key const& key)
    {
        static_assert(Key::size() >= 2, "Key needs at least two bytes");
        auto const* bytes = key.data();
        auto const prefix = (static_cast<std::size_t>(bytes[0]) << 8) | bytes[1];
        return prefix >> (16 - ShardBits);
    }

    /**
     * The shard map at `index`, or nullptr if it was never written or was emptied.
     */
    [[nodiscard]] shard_type const*
    shard(std::size_t index) const
    {
        return table_ ? table_->shards[index].get() : nullptr;
    }

    [[nodiscard]] size_type
    size() const
    {
        return size_;
    }

    [[nodiscard]] bool
    empty() const
    {
        return size_ == 0;
    }

    [[nodiscard]] const_iterator
    begin() const
    {
        if (!table_)
            return end();
        return const_iterator(table_.get(), 0);
    }

    [[nodiscard]] const_iterator
    end() const
    {
        return const_iterator();
    }

    [[nodiscard]] const_iterator
    cbegin() const
    {
        return begin();
    }

    [[nodiscard]] const_iterator
    cend() const
    {
        return end();
    }

    [[nodiscard]] const_iterator
    find(Key const& key) const
    {
        auto const index = shardOf(key);
        auto const* const shard = this->shard(index);
        if (shard == nullptr)
            return end();
        auto const it = shard->find(key);
        if (it == shard->end())
            return end();
        return const_iterator(table_.get(), index, it);
    }

    [[nodiscard]] bool
    contains(Key const& key) const
    {
        auto const* const shard = this->shard(shardOf(key));
        return shard != nullptr && shard->contains(key);
    }

    [[nodiscard]] const_iterator
    lower_bound(Key const& key) const
    {
        return bound(key, [&key](shard_type const& shard) { return shard.lower_bound(key); });
    }

    [[nodiscard]] const_iterator
    upper_bound(Key const& key) const
    {
        return bound(key, [&key](shard_type const& shard) { return shard.upper_bound(key); });
    }

    /**
     * Inserts `key` with a value built from `args` unless `key` is present.
     */
    template <class... Args>
    std::pair<iterator, bool>
    try_emplace(Key const& key, Args&&... args)
    {
        auto const index = shardOf(key);
        auto& shard = writableShard(index);
        auto const [it, inserted] = shard.try_emplace(key, std::forward<Args>(args)...);
        if (inserted)
            added(index);
        return {iterator(index, it), inserted};
    }

    template <class M>
    std::pair<iterator, bool>
    insert_or_assign(Key const& key, M&& value)
    {
        auto const index = shardOf(key);
        auto& shard = writableShard(index);
        auto const [it, inserted] = shard.insert_or_assign(key, std::forward<M>(value));
        if (inserted)
            added(index);
        return {iterator(index, it), inserted};
    }

    /**
     * Removes `key`; returns the number of elements removed.
     */
    size_type
    erase(Key const& key)
    {
        auto const index = shardOf(key);
        if (!contains(key))
            return 0;
        writableShard(index).erase(key);
        removed(index);
        return 1;
    }

    void
    erase(iterator pos)
    {
        auto const index = pos.index_;
        if (!ownsShard(index))
        {
            // The map was copied after `pos` was returned, so clone first.
            auto const key = pos.it_->first;
            erase(key);
            return;
        }
        table_->shards[index]->erase(pos.it_);
        removed(index);
    }

private:
    template <class Bound>
    const_iterator
    bound(Key const& key, Bound const& inShard) const
    {
        if (!table_)
            return end();
        auto const index = shardOf(key);
        if (auto const& shard = table_->shards[index])
        {
            auto const it = inShard(*shard);
            if (it != shard->end())
                return const_iterator(table_.get(), index, it);
        }
        return const_iterator(table_.get(), index + 1);
    }

    // True when no other copy can reach the table or shard `index`.
    [[nodiscard]] bool
    ownsShard(std::size_t index) const
    {
        if (!table_ || table_.use_count() != 1 || table_->shards[index].use_count() != 1)
            return false;
        // Orders the last co-owner's reads, released with its count, before our writes.
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
    }

    shard_type&
    writableShard(std::size_t index)
    {
        if (!table_)
        {
            table_ = std::make_shared<Table>();
        }
        else if (table_.use_count() != 1)
        {
            table_ = std::make_shared<Table>(*table_);
        }
        auto& shard = table_->shards[index];
        if (!shard)
        {
            shard = std::make_shared<shard_type>();
        }
        else if (shard.use_count() != 1)
        {
            shard = std::make_shared<shard_type>(*shard);
        }
        // Orders the last co-owner's reads, released with its count, before our writes.
        std::atomic_thread_fence(std::memory_order_acquire);
        return *shard;
    }

    void
    added(std::size_t index)
    {
        ++size_;
        table_->occupied[index / kWordBits] |= std::uint64_t{1} << (index % kWordBits);
    }

    void
    removed(std::size_t index)
    {
        --size_;
        auto& shard = table_->shards[index];
        if (shard->empty())
        {
            shard.reset();
            table_->occupied[index / kWordBits] &= ~(std::uint64_t{1} << (index % kWordBits));
        }
    }
};

}  // namespace xrpl
