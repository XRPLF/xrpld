#include <xrpl/basics/ShardedCowMap.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/xor_shift_engine.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

using Map = ShardedCowMap<uint256, std::uint64_t>;
// Splits into shards past 8 keys, and on the first key.
using SplitEarly = ShardedCowMap<uint256, std::uint64_t, 12, 8>;
using AlwaysSharded = ShardedCowMap<uint256, std::uint64_t, 12, 0>;
// The narrowest, an odd and the widest split.
using OneBit = ShardedCowMap<uint256, std::uint64_t, 1, 0>;
using SevenBits = ShardedCowMap<uint256, std::uint64_t, 7, 8>;
using SixteenBits = ShardedCowMap<uint256, std::uint64_t, 16, 0>;
using Model = std::map<uint256, std::uint64_t>;

// Keys drawn from a few top-byte prefixes so some shards stay empty, others
// hold many keys, and probes land on shard boundaries.
class KeySource
{
    beast::XorShiftEngine& rng_;
    std::vector<std::uint8_t> prefixes_{0x00, 0x00, 0x01, 0x10, 0x7f, 0x80, 0xa5, 0xff, 0xff};

public:
    explicit KeySource(beast::XorShiftEngine& rng) : rng_(rng)
    {
    }

    uint256
    operator()()
    {
        uint256 key;
        for (auto& byte : key)
            byte = static_cast<std::uint8_t>(rng_());
        auto const kind = rng_() % 8;
        if (kind < 5)
        {
            key.data()[0] = prefixes_[rng_() % prefixes_.size()];
            // A narrow second byte puts several keys in one shard.
            key.data()[1] = static_cast<std::uint8_t>(rng_() % 3) << 4;
        }
        else if (kind == 5)
        {
            // Last or first key of a shard.
            auto const fill = (rng_() % 2) != 0u ? 0xff : 0x00;
            for (std::size_t i = 2; i < uint256::size(); ++i)
                key.data()[i] = fill;
            key.data()[1] = (key.data()[1] & 0xf0) | (fill & 0x0f);
        }
        return key;
    }
};

template <class MapT>
void
expectSame(MapT const& map, Model const& model)
{
    ASSERT_EQ(map.size(), model.size());
    ASSERT_EQ(map.empty(), model.empty());
    auto it = map.begin();
    for (auto const& [key, value] : model)
    {
        ASSERT_NE(it, map.end());
        EXPECT_EQ(it->first, key);
        EXPECT_EQ(it->second, value);
        // An iterator reached by walking equals the one find() gives.
        EXPECT_EQ(map.find(key), it);
        ++it;
    }
    EXPECT_EQ(it, map.end());
    EXPECT_EQ(static_cast<std::size_t>(std::distance(map.begin(), map.end())), model.size());
}

template <class MapT>
void
expectSameBounds(MapT const& map, Model const& model, uint256 const& probe)
{
    auto const found = map.find(probe);
    auto const modelFound = model.find(probe);
    EXPECT_EQ(found == map.end(), modelFound == model.end());
    if (modelFound != model.end() && found != map.end())
    {
        EXPECT_EQ(found->first, modelFound->first);
        EXPECT_EQ(found->second, modelFound->second);
    }
    EXPECT_EQ(map.contains(probe), model.contains(probe));

    auto const lower = map.lowerBound(probe);
    auto const modelLower = model.lower_bound(probe);
    ASSERT_EQ(lower == map.end(), modelLower == model.end());
    if (modelLower != model.end())
    {
        EXPECT_EQ(lower->first, modelLower->first);
        EXPECT_EQ(map.find(modelLower->first), lower);
    }

    auto const upper = map.upperBound(probe);
    auto const modelUpper = model.upper_bound(probe);
    ASSERT_EQ(upper == map.end(), modelUpper == model.end());
    if (modelUpper != model.end())
    {
        EXPECT_EQ(upper->first, modelUpper->first);
        // Walking on from upperBound visits the same successors as the model.
        auto it = upper;
        auto modelIt = modelUpper;
        for (int i = 0; i < 4 && modelIt != model.end(); ++i, ++it, ++modelIt)
        {
            ASSERT_NE(it, map.end());
            EXPECT_EQ(it->first, modelIt->first);
        }
    }
}

}  // namespace

TEST(ShardedCowMap, shard_index_is_the_top_twelve_bits)
{
    uint256 key;
    EXPECT_EQ(Map::shardOf(key), 0u);
    key.data()[0] = 0xab;
    key.data()[1] = 0xcd;
    EXPECT_EQ(Map::shardOf(key), 0xabcu);
    key.data()[0] = 0xff;
    key.data()[1] = 0xff;
    EXPECT_EQ(Map::shardOf(key), Map::kShardCount - 1);
    // Prefix order agrees with key order.
    uint256 low;
    low.data()[0] = 0x12;
    low.data()[1] = 0x3f;
    for (std::size_t i = 2; i < uint256::size(); ++i)
        low.data()[i] = 0xff;
    uint256 high;
    high.data()[0] = 0x12;
    high.data()[1] = 0x40;
    EXPECT_LT(low, high);
    EXPECT_LT(Map::shardOf(low), Map::shardOf(high));
}

namespace {

template <class MapT>
void
randomOperationsMatchStdMap()
{
    for (std::uint64_t seed = 1; seed <= 20; ++seed)
    {
        beast::XorShiftEngine rng(seed);
        KeySource nextKey(rng);
        MapT map;
        Model model;
        std::vector<std::pair<MapT, Model>> snapshots;

        for (int step = 0; step < 4000; ++step)
        {
            auto const key = nextKey();
            auto const value = rng();
            switch (rng() % 9)
            {
                case 0:
                case 1: {
                    auto const [it, inserted] = map.tryEmplace(key, value);
                    auto const [modelIt, modelInserted] = model.try_emplace(key, value);
                    EXPECT_EQ(inserted, modelInserted);
                    EXPECT_EQ(it->first, key);
                    EXPECT_EQ(it->second, modelIt->second);
                    break;
                }
                case 2: {
                    auto const inserted = map.insertOrAssign(key, value).second;
                    EXPECT_EQ(inserted, model.insert_or_assign(key, value).second);
                    break;
                }
                case 3: {
                    // Replace the value of an existing key through the
                    // iterator returned by tryEmplace.
                    if (model.empty())
                        break;
                    auto const existing =
                        std::next(model.begin(), static_cast<std::ptrdiff_t>(rng() % model.size()));
                    auto const [it, inserted] = map.tryEmplace(existing->first, 0);
                    EXPECT_FALSE(inserted);
                    it->second = value;
                    existing->second = value;
                    break;
                }
                case 4: {
                    EXPECT_EQ(map.erase(key), model.erase(key));
                    break;
                }
                case 5: {
                    // Erase an existing key through its iterator.
                    if (model.empty())
                        break;
                    auto const existing =
                        std::next(model.begin(), static_cast<std::ptrdiff_t>(rng() % model.size()));
                    auto const [it, inserted] = map.tryEmplace(existing->first, 0);
                    EXPECT_FALSE(inserted);
                    map.erase(it);
                    model.erase(existing);
                    break;
                }
                case 6: {
                    if (rng() % 50 == 0)
                        snapshots.emplace_back(map, model);
                    break;
                }
                default:
                    break;
            }
            expectSameBounds(map, model, nextKey());
            if (!model.empty())
            {
                auto const existing =
                    std::next(model.begin(), static_cast<std::ptrdiff_t>(rng() % model.size()));
                expectSameBounds(map, model, existing->first);
            }
            ASSERT_EQ(map.size(), model.size());
            if (step % 500 == 0)
                expectSame(map, model);
        }
        expectSame(map, model);
        // Every copy still holds exactly what the map held when it was taken.
        for (auto const& [copy, copyModel] : snapshots)
            expectSame(copy, copyModel);
    }
}

}  // namespace

TEST(ShardedCowMap, random_operations_match_std_map)
{
    randomOperationsMatchStdMap<Map>();
}

TEST(ShardedCowMap, random_operations_match_std_map_split_early)
{
    randomOperationsMatchStdMap<SplitEarly>();
}

TEST(ShardedCowMap, random_operations_match_std_map_always_sharded)
{
    randomOperationsMatchStdMap<AlwaysSharded>();
}

TEST(ShardedCowMap, random_operations_match_std_map_other_shard_bits)
{
    randomOperationsMatchStdMap<OneBit>();
    randomOperationsMatchStdMap<SevenBits>();
    randomOperationsMatchStdMap<SixteenBits>();
}

TEST(ShardedCowMap, mutating_a_copy_leaves_the_original_unchanged)
{
    beast::XorShiftEngine rng(7);
    KeySource nextKey(rng);
    Map original;
    Model model;
    for (int i = 0; i < 3000; ++i)
    {
        auto const key = nextKey();
        original.tryEmplace(key, i);
        model.try_emplace(key, i);
    }

    Map copy(original);
    Model copyModel(model);
    for (int i = 0; i < 2000; ++i)
    {
        auto const key = nextKey();
        if ((rng() % 3) == 0u)
        {
            EXPECT_EQ(copy.erase(key), copyModel.erase(key));
        }
        else
        {
            copy.insertOrAssign(key, rng());
            copyModel.insert_or_assign(key, copy.find(key)->second);
        }
    }
    expectSame(original, model);
    expectSame(copy, copyModel);

    // And the other way round: mutating the original leaves the copy alone.
    for (auto const& [key, value] : model)
        original.insertOrAssign(key, value + 1);
    expectSame(copy, copyModel);
}

TEST(ShardedCowMap, copy_shares_untouched_shards)
{
    beast::XorShiftEngine rng(11);
    Map original;
    for (int i = 0; i < 20000; ++i)
    {
        uint256 key;
        for (auto& byte : key)
            byte = static_cast<std::uint8_t>(rng());
        original.tryEmplace(key, i);
    }

    Map copy(original);
    for (std::size_t i = 0; i < Map::kShardCount; ++i)
        EXPECT_EQ(copy.shard(i), original.shard(i));

    // One write clones exactly the shard holding the key.
    auto const key = original.begin()->first;
    auto const touched = Map::shardOf(key);
    copy.insertOrAssign(key, 42);
    for (std::size_t i = 0; i < Map::kShardCount; ++i)
    {
        if (i == touched)
        {
            EXPECT_NE(copy.shard(i), original.shard(i));
        }
        else
        {
            EXPECT_EQ(copy.shard(i), original.shard(i));
        }
    }
    EXPECT_NE(original.find(key)->second, 42u);
    EXPECT_EQ(copy.find(key)->second, 42u);

    // A second write to the same shard of the copy clones nothing more.
    auto const* clone = copy.shard(touched);
    copy.insertOrAssign(key, 43);
    EXPECT_EQ(copy.shard(touched), clone);

    // Once the original is gone the copy owns every shard and writes in place.
    original = Map{};
    auto const other = std::next(copy.begin(), 100)->first;
    auto const* shared = copy.shard(Map::shardOf(other));
    copy.insertOrAssign(other, 44);
    EXPECT_EQ(copy.shard(Map::shardOf(other)), shared);
}

TEST(ShardedCowMap, a_write_to_a_copy_clones_one_group_and_one_shard)
{
    beast::XorShiftEngine rng(11);
    Map original;
    for (int i = 0; i < 20000; ++i)
    {
        uint256 key;
        for (auto& byte : key)
            byte = static_cast<std::uint8_t>(rng());
        original.tryEmplace(key, i);
    }
    constexpr auto groupShards = Map::kShardCount / Map::kGroupCount;

    Map copy(original);
    EXPECT_EQ(copy.sharedGroups(original), Map::kGroupCount);

    auto const key = original.begin()->first;
    auto const touched = Map::shardOf(key);
    copy.insertOrAssign(key, 42);
    EXPECT_EQ(copy.sharedGroups(original), Map::kGroupCount - 1);
    for (std::size_t i = 0; i < Map::kShardCount; ++i)
    {
        if (i == touched)
        {
            EXPECT_NE(copy.shard(i), original.shard(i));
        }
        else
        {
            EXPECT_EQ(copy.shard(i), original.shard(i));
        }
    }

    // A write to another shard of the same group clones no other group.
    auto sameGroup = key;
    sameGroup.data()[1] ^= 0x10;
    ASSERT_EQ(Map::shardOf(sameGroup) / groupShards, touched / groupShards);
    ASSERT_NE(Map::shardOf(sameGroup), touched);
    ASSERT_FALSE(original.contains(sameGroup));
    copy.insertOrAssign(sameGroup, 43);
    EXPECT_EQ(copy.sharedGroups(original), Map::kGroupCount - 1);

    // A write to another group clones that group.
    auto otherGroup = key;
    otherGroup.data()[0] ^= 0x80;
    ASSERT_NE(Map::shardOf(otherGroup) / groupShards, touched / groupShards);
    ASSERT_FALSE(original.contains(otherGroup));
    copy.insertOrAssign(otherGroup, 44);
    EXPECT_EQ(copy.sharedGroups(original), Map::kGroupCount - 2);
    EXPECT_EQ(original.sharedGroups(copy), Map::kGroupCount - 2);
    EXPECT_FALSE(original.contains(sameGroup));
    EXPECT_FALSE(original.contains(otherGroup));
    EXPECT_NE(original.find(key)->second, 42u);
}

TEST(ShardedCowMap, erasing_the_last_key_of_a_shard_empties_it)
{
    AlwaysSharded map;
    uint256 key;
    key.data()[0] = 0x42;
    map.tryEmplace(key, 1);
    EXPECT_TRUE(map.sharded());
    EXPECT_NE(map.shard(AlwaysSharded::shardOf(key)), nullptr);
    EXPECT_EQ(map.erase(key), 1u);
    EXPECT_EQ(map.shard(AlwaysSharded::shardOf(key)), nullptr);
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(map.begin(), map.end());
    EXPECT_EQ(map.erase(key), 0u);
}

TEST(ShardedCowMap, starts_whole_and_splits_past_the_threshold)
{
    beast::XorShiftEngine rng(5);
    KeySource nextKey(rng);
    SplitEarly map;
    Model model;
    while (model.size() < 8)
    {
        auto const key = nextKey();
        map.tryEmplace(key, model.size());
        model.try_emplace(key, model.size());
    }
    EXPECT_FALSE(map.sharded());
    for (std::size_t i = 0; i < SplitEarly::kShardCount; ++i)
        EXPECT_EQ(map.shard(i), nullptr);
    expectSame(map, model);

    // A copy taken before the split keeps its contents and stays whole.
    SplitEarly const before(map);
    Model const beforeModel(model);
    while (model.size() < 9)
    {
        auto const key = nextKey();
        map.tryEmplace(key, model.size());
        model.try_emplace(key, model.size());
    }
    EXPECT_TRUE(map.sharded());
    EXPECT_FALSE(before.sharded());
    expectSame(map, model);
    expectSame(before, beforeModel);

    // Erasing back below the threshold keeps the shards.
    while (!model.empty())
    {
        EXPECT_EQ(map.erase(model.begin()->first), 1u);
        model.erase(model.begin());
    }
    EXPECT_TRUE(map.sharded());
    expectSame(map, model);

    // A whole map erased to empty holds nothing.
    SplitEarly small;
    small.tryEmplace(nextKey(), 1);
    small.erase(small.begin()->first);
    EXPECT_TRUE(small.empty());
    EXPECT_EQ(small.begin(), small.end());
    EXPECT_FALSE(small.sharded());
}

TEST(ShardedCowMap, move_keeps_the_contents)
{
    Map map;
    uint256 key;
    key.data()[5] = 1;
    map.tryEmplace(key, 1);
    Map moved(std::move(map));
    EXPECT_EQ(moved.size(), 1u);
    EXPECT_EQ(moved.find(key)->second, 1u);
    Map assigned;
    assigned = std::move(moved);
    EXPECT_EQ(assigned.size(), 1u);
    EXPECT_EQ(std::distance(assigned.begin(), assigned.end()), 1);
}

TEST(ShardedCowMap, iterators_of_a_copy_survive_writes_to_the_original)
{
    beast::XorShiftEngine rng(3);
    KeySource nextKey(rng);
    Map original;
    Model model;
    for (int i = 0; i < 500; ++i)
    {
        auto const key = nextKey();
        original.tryEmplace(key, i);
        model.try_emplace(key, i);
    }
    Map const copy(original);
    auto it = copy.begin();
    for (int i = 0; i < 1000; ++i)
        original.insertOrAssign(nextKey(), i);
    for (auto const& [key, value] : model)
    {
        ASSERT_NE(it, copy.end());
        EXPECT_EQ(it->first, key);
        EXPECT_EQ(it->second, value);
        ++it;
    }
    EXPECT_EQ(it, copy.end());
}

}  // namespace xrpl::test
