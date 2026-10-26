#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>
#include <shamap/common.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>

namespace xrpl::tests {

namespace {

enum class Op : std::uint8_t { Add, Update, Delete };

struct Write
{
    Op op;
    UInt256 key;
    Blob data;
};

Blob
randomData(beast::XorShiftEngine& rng)
{
    std::uniform_int_distribution<std::size_t> len(kMinShaMapItemBytes, 200);
    Blob data(len(rng));
    for (auto& b : data)
        b = static_cast<std::uint8_t>(rng());
    return data;
}

UInt256
randomKey(beast::XorShiftEngine& rng)
{
    UInt256 key;
    for (auto& b : key)
        b = static_cast<std::uint8_t>(rng());
    return key;
}

// Makes `w` on `map`, failing the test if the map refuses it.
void
make(SHAMap& map, Write const& w)
{
    switch (w.op)
    {
        case Op::Add:
            ASSERT_TRUE(map.addGiveItem(
                SHAMapNodeType::TnAccountState, makeShamapitem(w.key, makeSlice(w.data))));
            break;
        case Op::Update:
            ASSERT_TRUE(map.updateGiveItem(
                SHAMapNodeType::TnAccountState, makeShamapitem(w.key, makeSlice(w.data))));
            break;
        case Op::Delete:
            ASSERT_TRUE(map.delItem(w.key));
            break;
    }
}

// Every key and item a map holds.
std::map<UInt256, Blob>
contents(SHAMap const& map)
{
    std::map<UInt256, Blob> out;
    for (auto const& item : map)
        out.emplace(item.key(), Blob(item.slice().begin(), item.slice().end()));
    return out;
}

// Makes `writes` on `serial` one by one and on `parallel` by root branch, and expects the maps
// to match.
void
expectSame(SHAMap& serial, SHAMap& parallel, std::vector<Write> const& writes, unsigned workers)
{
    for (auto const& w : writes)
        make(serial, w);
    std::vector<UInt256> keys;
    keys.reserve(writes.size());
    for (auto const& w : writes)
        keys.push_back(w.key);
    parallel.writeByBranch(
        keys, [&](SHAMap& map, std::size_t i) { make(map, writes[i]); }, workers);
    EXPECT_EQ(parallel.getHash(), serial.getHash());
    EXPECT_EQ(contents(parallel), contents(serial));
}

// A key under root branch `branch` whose second nibble is `second`.
UInt256
keyUnder(unsigned branch, unsigned second, beast::XorShiftEngine& rng)
{
    auto key = randomKey(rng);
    key.data()[0] = static_cast<std::uint8_t>((branch << 4) | second);
    return key;
}

}  // namespace

// Random adds, updates and deletes made by root branch on several threads leave a map as making
// them one by one does, over maps sharing nodes with earlier snapshots.
TEST(SHAMapWriteByBranch, random_writes_match_writes_in_turn)
{
    beast::Journal const j{TestSink::instance()};
    beast::XorShiftEngine rng{20261026};
    for (unsigned const workers : {1u, 2u, 3u, 8u, 16u})
    {
        for (int trial = 0; trial < 6; ++trial)
        {
            TestNodeFamily f(j);
            SHAMap serial{SHAMapType::STATE, f};
            SHAMap parallel{SHAMapType::STATE, f};
            std::set<UInt256> present;
            std::vector<std::shared_ptr<SHAMap>> snapshots;
            std::uniform_int_distribution<int> batch(0, 600);
            for (int round = 0; round < 6; ++round)
            {
                std::vector<Write> writes;
                std::set<UInt256> written;
                auto const n = batch(rng);
                for (int i = 0; i < n; ++i)
                {
                    auto const action = rng() % 10;
                    if (present.empty() || action < 5)
                    {
                        auto const key = randomKey(rng);
                        if (present.contains(key) || !written.insert(key).second)
                            continue;
                        writes.push_back({.op = Op::Add, .key = key, .data = randomData(rng)});
                        continue;
                    }
                    auto it = present.lower_bound(randomKey(rng));
                    if (it == present.end())
                        it = present.begin();
                    if (!written.insert(*it).second)
                        continue;
                    if (action < 8)
                    {
                        writes.push_back({.op = Op::Update, .key = *it, .data = randomData(rng)});
                    }
                    else
                    {
                        writes.push_back({.op = Op::Delete, .key = *it, .data = {}});
                    }
                }
                expectSame(serial, parallel, writes, workers);
                for (auto const& w : writes)
                {
                    if (w.op == Op::Delete)
                    {
                        present.erase(w.key);
                    }
                    else
                    {
                        present.insert(w.key);
                    }
                }

                serial.flushDirty(NodeObjectType::AccountNode);
                parallel.flushDirty(NodeObjectType::AccountNode);
                snapshots.push_back(parallel.snapShot(false));
                snapshots.push_back(serial.snapShot(false));
            }
        }
    }
}

// Writes that empty a root branch, fill an empty one, fold a branch's inner node into its last
// leaf, split a branch's leaf into an inner node, and change nothing.
TEST(SHAMapWriteByBranch, root_branch_shapes_match_writes_in_turn)
{
    beast::Journal const j{TestSink::instance()};
    beast::XorShiftEngine rng{7};
    TestNodeFamily f(j);
    SHAMap serial{SHAMapType::STATE, f};
    SHAMap parallel{SHAMapType::STATE, f};

    // Branch 1: two leaves under one inner node; branch 2: one leaf; branch 3: three leaves;
    // branch 4: one leaf left as it is; branches 5 to 15: many leaves.
    auto const fold = keyUnder(1, 0, rng);
    auto const foldKept = keyUnder(1, 1, rng);
    auto const split = keyUnder(2, 0, rng);
    std::vector<UInt256> const emptied{
        keyUnder(3, 0, rng), keyUnder(3, 5, rng), keyUnder(3, 9, rng)};
    auto const unchanged = keyUnder(4, 0, rng);
    auto const unchangedData = randomData(rng);

    std::vector<Write> seed{
        {.op = Op::Add, .key = fold, .data = randomData(rng)},
        {.op = Op::Add, .key = foldKept, .data = randomData(rng)},
        {.op = Op::Add, .key = split, .data = randomData(rng)},
        {.op = Op::Add, .key = unchanged, .data = unchangedData}};
    for (auto const& key : emptied)
        seed.push_back({.op = Op::Add, .key = key, .data = randomData(rng)});
    for (unsigned branch = 5; branch < 16; ++branch)
    {
        for (unsigned second = 0; second < 16; ++second)
        {
            seed.push_back(
                {.op = Op::Add, .key = keyUnder(branch, second, rng), .data = randomData(rng)});
        }
    }
    for (auto const& w : seed)
    {
        make(serial, w);
        make(parallel, w);
    }
    serial.flushDirty(NodeObjectType::AccountNode);
    parallel.flushDirty(NodeObjectType::AccountNode);
    auto const serialSnap = serial.snapShot(false);
    auto const parallelSnap = parallel.snapShot(false);

    std::vector<Write> writes{
        {.op = Op::Delete, .key = fold, .data = {}},
        {.op = Op::Add, .key = keyUnder(2, 0, rng), .data = randomData(rng)},
        {.op = Op::Add, .key = keyUnder(0, 3, rng), .data = randomData(rng)},
        {.op = Op::Update, .key = unchanged, .data = unchangedData}};
    for (auto const& key : emptied)
        writes.push_back({.op = Op::Delete, .key = key, .data = {}});
    for (unsigned branch = 5; branch < 16; ++branch)
        writes.push_back({.op = Op::Add, .key = keyUnder(branch, 7, rng), .data = randomData(rng)});
    expectSame(serial, parallel, writes, 4);
}

// A write that throws on a thread is rethrown to the caller once every thread has stopped.
TEST(SHAMapWriteByBranch, a_throwing_write_is_rethrown)
{
    beast::Journal const j{TestSink::instance()};
    beast::XorShiftEngine rng{11};
    TestNodeFamily f(j);
    SHAMap map{SHAMapType::STATE, f};
    std::vector<UInt256> keys;
    keys.reserve(16);
    for (unsigned branch = 0; branch < 16; ++branch)
        keys.push_back(keyUnder(branch, 0, rng));
    auto const data = randomData(rng);
    EXPECT_THROW(
        map.writeByBranch(
            keys,
            [&](SHAMap& m, std::size_t i) {
                if (i == 9)
                    throw std::runtime_error("write failed");
                m.addGiveItem(
                    SHAMapNodeType::TnAccountState, makeShamapitem(keys[i], makeSlice(data)));
            },
            4),
        std::runtime_error);
}

}  // namespace xrpl::tests
