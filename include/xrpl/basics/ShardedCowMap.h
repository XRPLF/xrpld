#pragma once

#include <algorithm>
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
 * A map starts as one `std::map` held by `std::shared_ptr`, so copying it
 * copies one pointer and the first write after a copy clones that one map.
 * Once it holds more than SplitSize keys it is split, for good, into
 * 2^ShardBits shards by the top ShardBits bits of the key, each a `std::map`
 * held by `std::shared_ptr`. The shard pointers live in 2^(ShardBits/2) groups
 * of 2^(ShardBits - ShardBits/2), each group held by `std::shared_ptr` from one
 * table, itself held by `std::shared_ptr`, so copying a split map still copies
 * one pointer. A write to a split map clones the table if another copy holds
 * it, then the group holding the key if another table holds it, then the shard
 * holding the key if another group holds it; every other group and shard stays
 * shared. With ShardBits 12 the first write after a copy copies two arrays of
 * 64 pointers, not one of 4,096. Small maps never pay for the table.
 *
 * `Key` must be a byte sequence of at least two bytes (`data()`, `size()`)
 * whose `operator<` is lexicographic on unsigned bytes, as `BaseUInt` is. Then
 * every key of shard i sorts before every key of shard i + 1, so iteration,
 * `find`, `lowerBound` and `upperBound` give the results and the order of a
 * single `std::map` holding the same keys.
 *
 * Thread safety: copies that share storage may be used from different threads
 * at once, any number of readers per copy or one writer per copy, because a
 * write never changes a map, group or table that another copy can reach.
 *
 * Iterators: a `ConstIterator` stays valid while the copy it came from lives,
 * its element is not erased and that copy is not split, and keeps walking the
 * map or shard it is in even if that copy later clones it. The `Iterator`
 * returned by `tryEmplace` and `insertOrAssign` gives write access to one
 * element until the next write to the map or a copy of it, and cannot be
 * advanced.
 */
template <class Key, class T, std::size_t ShardBits = 12, std::size_t SplitSize = 1024>
class ShardedCowMap
{
    static_assert(ShardBits > 0 && ShardBits <= 16, "ShardBits must be in [1, 16]");

public:
    using key_type = Key;
    using mapped_type = T;
    using value_type = std::pair<Key const, T>;
    using size_type = std::size_t;
    using ShardType = std::map<Key, T, std::less<>>;

    static constexpr std::size_t kShardCount = std::size_t{1} << ShardBits;
    static constexpr std::size_t kGroupCount = std::size_t{1} << (ShardBits / 2);

private:
    // A shard index is its group in the high bits and its slot in the group in the low bits.
    static constexpr std::size_t kSlotBits = ShardBits - (ShardBits / 2);
    static constexpr std::size_t kGroupShards = std::size_t{1} << kSlotBits;
    static constexpr std::size_t kSlotMask = kGroupShards - 1;
    static_assert(kGroupCount * kGroupShards == kShardCount, "groups must cover every shard");
    static_assert(
        kGroupCount <= kGroupShards && kGroupShards <= 2 * kGroupCount,
        "a group holds as many shards as there are groups, or twice as many");

    static constexpr std::size_t kWordBits = 64;

    // One bit per slot of N; bit i set means slot i holds at least one key.
    template <std::size_t N>
    struct Occupied
    {
        std::array<std::uint64_t, (N + kWordBits - 1) / kWordBits> words{};

        void
        set(std::size_t i)
        {
            words[i / kWordBits] |= std::uint64_t{1} << (i % kWordBits);
        }

        void
        reset(std::size_t i)
        {
            words[i / kWordBits] &= ~(std::uint64_t{1} << (i % kWordBits));
        }

        [[nodiscard]] bool
        none() const
        {
            return std::ranges::all_of(words, [](std::uint64_t word) { return word == 0; });
        }

        // The first set bit at or after `from`, or N if there is none.
        [[nodiscard]] std::size_t
        next(std::size_t from) const
        {
            while (from < N)
            {
                auto const word = from / kWordBits;
                auto const bits = words[word] >> (from % kWordBits);
                if (bits != 0)
                    return from + static_cast<std::size_t>(std::countr_zero(bits));
                from = (word + 1) * kWordBits;
            }
            return N;
        }
    };

    struct Group
    {
        Occupied<kGroupShards> occupied;
        std::array<std::shared_ptr<ShardType>, kGroupShards> shards{};
    };

    // Bit g set means group g holds at least one key, so it is non-null.
    struct Table
    {
        Occupied<kGroupCount> occupied;
        std::array<std::shared_ptr<Group>, kGroupCount> groups{};
    };

    // Every key while the map is not split; null once it is, or when empty.
    std::shared_ptr<ShardType> whole_;
    // The shards once the map is split.
    std::shared_ptr<Table> table_;
    size_type size_ = 0;

    // The first occupied shard at or after `from`, or kShardCount if there is none.
    static std::size_t
    nextOccupied(Table const& table, std::size_t from)
    {
        auto const first = from >> kSlotBits;
        for (auto group = table.occupied.next(first); group < kGroupCount;
             group = table.occupied.next(group + 1))
        {
            auto const slot =
                table.groups[group]->occupied.next(group == first ? from & kSlotMask : 0);
            if (slot < kGroupShards)
                return (group << kSlotBits) | slot;
        }
        return kShardCount;
    }

    // The shard map at `index` in `table`, or nullptr if it holds none.
    static ShardType const*
    shardAt(Table const& table, std::size_t index)
    {
        auto const& group = table.groups[index >> kSlotBits];
        return group ? group->shards[index & kSlotMask].get() : nullptr;
    }

public:
    class ConstIterator
    {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = ShardedCowMap::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = value_type const*;
        using reference = value_type const&;

        ConstIterator() = default;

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

        ConstIterator&
        operator++()
        {
            ++it_;
            if (it_ == end_)
                seek(index_ + 1);
            return *this;
        }

        ConstIterator
        operator++(int)
        {
            auto const result = *this;
            ++*this;
            return result;
        }

        friend bool
        operator==(ConstIterator const& lhs, ConstIterator const& rhs)
        {
            return lhs.index_ == rhs.index_ && (lhs.index_ == kShardCount || lhs.it_ == rhs.it_);
        }

    private:
        friend class ShardedCowMap;

        // Null while walking a map that is not split.
        Table const* table_ = nullptr;
        std::size_t index_ = kShardCount;
        ShardType::const_iterator it_{};
        // End of the map or shard being walked, kept so a later clone of it
        // does not end the walk early or late.
        ShardType::const_iterator end_{};

        ConstIterator(
            Table const* table,
            std::size_t index,
            ShardType::const_iterator it,
            ShardType::const_iterator end)
            : table_(table), index_(index), it_(it), end_(end)
        {
        }

        // Positions on the first key of the first occupied shard at or after `from`.
        ConstIterator(Table const* table, std::size_t from) : table_(table)
        {
            seek(from);
        }

        void
        seek(std::size_t from)
        {
            index_ = table_ == nullptr ? kShardCount : nextOccupied(*table_, from);
            if (index_ == kShardCount)
                return;
            auto const& shard = *shardAt(*table_, index_);
            it_ = shard.begin();
            end_ = shard.end();
        }
    };

    /**
     * Write access to one element; it cannot be advanced.
     */
    class Iterator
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
        ShardType::iterator it_;

        Iterator(std::size_t index, ShardType::iterator it) : index_(index), it_(it)
        {
        }
    };

    ShardedCowMap() = default;
    ShardedCowMap(ShardedCowMap const&) = default;
    ShardedCowMap&
    operator=(ShardedCowMap const&) = default;

    ShardedCowMap(ShardedCowMap&& other) noexcept
        : whole_(std::move(other.whole_))
        , table_(std::move(other.table_))
        , size_(std::exchange(other.size_, 0))
    {
    }

    ShardedCowMap&
    operator=(ShardedCowMap&& other) noexcept
    {
        if (this != &other)
        {
            whole_ = std::move(other.whole_);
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
     * True once the map has been split into shards.
     */
    [[nodiscard]] bool
    sharded() const
    {
        return table_ != nullptr;
    }

    /**
     * The shard map at `index`, or nullptr if the map is not split or that
     * shard was never written or was emptied.
     */
    [[nodiscard]] ShardType const*
    shard(std::size_t index) const
    {
        return table_ ? shardAt(*table_, index) : nullptr;
    }

    /**
     * For tests: the number of groups of shards this map and `other` hold
     * through the same pointer.
     */
    [[nodiscard]] std::size_t
    sharedGroups(ShardedCowMap const& other) const
    {
        if (!table_ || !other.table_)
            return 0;
        std::size_t shared = 0;
        for (std::size_t i = 0; i < kGroupCount; ++i)
        {
            auto const& group = table_->groups[i];
            if (group && group == other.table_->groups[i])
                ++shared;
        }
        return shared;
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

    [[nodiscard]] ConstIterator
    begin() const
    {
        if (table_)
            return ConstIterator(table_.get(), 0);
        if (whole_ && !whole_->empty())
            return ConstIterator(nullptr, 0, whole_->begin(), whole_->end());
        return end();
    }

    [[nodiscard]] ConstIterator
    end() const
    {
        return ConstIterator();
    }

    [[nodiscard]] ConstIterator
    cbegin() const
    {
        return begin();
    }

    [[nodiscard]] ConstIterator
    cend() const
    {
        return end();
    }

    [[nodiscard]] ConstIterator
    find(Key const& key) const
    {
        auto const index = shardOf(key);
        auto const* const map = mapFor(index);
        if (map == nullptr)
            return end();
        auto const it = map->find(key);
        if (it == map->end())
            return end();
        return ConstIterator(table_.get(), walkIndex(index), it, map->end());
    }

    [[nodiscard]] bool
    contains(Key const& key) const
    {
        auto const* const map = mapFor(shardOf(key));
        return map != nullptr && map->contains(key);
    }

    [[nodiscard]] ConstIterator
    lowerBound(Key const& key) const
    {
        return bound(key, [&key](ShardType const& map) { return map.lower_bound(key); });
    }

    [[nodiscard]] ConstIterator
    upperBound(Key const& key) const
    {
        return bound(key, [&key](ShardType const& map) { return map.upper_bound(key); });
    }

    /**
     * Inserts `key` with a value built from `args` unless `key` is present.
     */
    template <class... Args>
    std::pair<Iterator, bool>
    tryEmplace(Key const& key, Args&&... args)
    {
        auto const index = shardOf(key);
        auto& map = writableForInsert(index);
        auto const [it, inserted] = map.try_emplace(key, std::forward<Args>(args)...);
        if (inserted)
            added(index);
        return {Iterator(index, it), inserted};
    }

    template <class M>
    std::pair<Iterator, bool>
    insertOrAssign(Key const& key, M&& value)
    {
        auto const index = shardOf(key);
        auto& map = writableForInsert(index);
        auto const [it, inserted] = map.insert_or_assign(key, std::forward<M>(value));
        if (inserted)
            added(index);
        return {Iterator(index, it), inserted};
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
        writable(index).erase(key);
        removed(index);
        return 1;
    }

    void
    erase(Iterator pos)
    {
        auto const index = pos.index_;
        if (!owns(index))
        {
            // The map was copied after `pos` was returned, so clone first.
            auto const key = pos.it_->first;
            erase(key);
            return;
        }
        slot(index)->erase(pos.it_);
        removed(index);
    }

private:
    // The index a ConstIterator records: the shard once split, else 0 as begin() gives.
    [[nodiscard]] std::size_t
    walkIndex(std::size_t index) const
    {
        return table_ ? index : 0;
    }

    // The map holding keys of shard `index`, or nullptr if there is none.
    [[nodiscard]] ShardType const*
    mapFor(std::size_t index) const
    {
        return table_ ? shardAt(*table_, index) : whole_.get();
    }

    // The pointer holding keys of shard `index`; once split, its group must exist.
    std::shared_ptr<ShardType>&
    slot(std::size_t index)
    {
        return table_ ? table_->groups[index >> kSlotBits]->shards[index & kSlotMask] : whole_;
    }

    template <class Bound>
    [[nodiscard]] ConstIterator
    bound(Key const& key, Bound const& inMap) const
    {
        auto const index = shardOf(key);
        if (auto const* const map = mapFor(index))
        {
            auto const it = inMap(*map);
            if (it != map->end())
                return ConstIterator(table_.get(), walkIndex(index), it, map->end());
        }
        return ConstIterator(table_.get(), index + 1);
    }

    // True when no other copy can reach the table, group or map holding shard `index`.
    [[nodiscard]] bool
    owns(std::size_t index) const
    {
        if (table_)
        {
            if (table_.use_count() != 1)
                return false;
            auto const& group = table_->groups[index >> kSlotBits];
            if (!group || group.use_count() != 1)
                return false;
        }
        auto const& map =
            table_ ? table_->groups[index >> kSlotBits]->shards[index & kSlotMask] : whole_;
        if (!map || map.use_count() != 1)
            return false;
        // Orders the last co-owner's reads, released with its count, before our writes.
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
    }

    // The map for shard `index`, splitting first if one more key would pass SplitSize.
    ShardType&
    writableForInsert(std::size_t index)
    {
        if (!table_ && size_ >= SplitSize)
            split();
        return writable(index);
    }

    // Points `ptr` at an object no other owner can reach: new if null, a clone if shared.
    template <class U>
    static U&
    own(std::shared_ptr<U>& ptr)
    {
        if (!ptr)
        {
            ptr = std::make_shared<U>();
        }
        else if (ptr.use_count() != 1)
        {
            ptr = std::make_shared<U>(*ptr);
        }
        else
        {
            // Orders the last co-owner's reads, released with its count, before our writes.
            std::atomic_thread_fence(std::memory_order_acquire);
        }
        return *ptr;
    }

    ShardType&
    writable(std::size_t index)
    {
        if (!table_)
            return own(whole_);
        auto& group = own(own(table_).groups[index >> kSlotBits]);
        return own(group.shards[index & kSlotMask]);
    }

    // Moves every key into shards, or copies them if another copy holds the map.
    void
    split()
    {
        auto table = std::make_shared<Table>();
        auto place = [&table](std::size_t index) -> ShardType& {
            auto& group = table->groups[index >> kSlotBits];
            if (!group)
            {
                group = std::make_shared<Group>();
                table->occupied.set(index >> kSlotBits);
            }
            auto& shard = group->shards[index & kSlotMask];
            if (!shard)
            {
                shard = std::make_shared<ShardType>();
                group->occupied.set(index & kSlotMask);
            }
            return *shard;
        };
        if (whole_ && whole_.use_count() == 1)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            while (!whole_->empty())
            {
                auto node = whole_->extract(whole_->begin());
                auto& shard = place(shardOf(node.key()));
                shard.insert(shard.end(), std::move(node));
            }
        }
        else if (whole_)
        {
            for (auto const& element : *whole_)
            {
                auto& shard = place(shardOf(element.first));
                shard.emplace_hint(shard.end(), element);
            }
        }
        whole_.reset();
        table_ = std::move(table);
    }

    void
    added(std::size_t index)
    {
        ++size_;
        if (table_)
        {
            table_->groups[index >> kSlotBits]->occupied.set(index & kSlotMask);
            table_->occupied.set(index >> kSlotBits);
        }
    }

    void
    removed(std::size_t index)
    {
        --size_;
        auto& map = slot(index);
        if (!map->empty())
            return;
        map.reset();
        if (!table_)
            return;
        auto& group = table_->groups[index >> kSlotBits];
        group->occupied.reset(index & kSlotMask);
        // An emptied group is freed so a set bit always names a live group.
        if (group->occupied.none())
        {
            group.reset();
            table_->occupied.reset(index >> kSlotBits);
        }
    }
};

}  // namespace xrpl
