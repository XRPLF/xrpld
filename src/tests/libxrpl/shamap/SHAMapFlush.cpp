#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>
#include <shamap/common.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <set>
#include <vector>

namespace xrpl::tests {

namespace {

// Apply the same random adds, updates and deletes to every map in `maps`.
void
mutate(std::vector<SHAMap*> const& maps, std::vector<UInt256>& keys, std::mt19937_64& rng)
{
    std::uniform_int_distribution<int> ops(1, 400);
    std::uniform_int_distribution<int> action(0, 9);
    std::uniform_int_distribution<std::size_t> len(kMinShaMapItemBytes, 300);
    auto const n = ops(rng);
    for (int i = 0; i < n; ++i)
    {
        auto const a = action(rng);
        if (keys.empty() || a < 5)
        {
            UInt256 key;
            for (auto& b : key)
                b = static_cast<std::uint8_t>(rng());
            Blob data(len(rng));
            for (auto& b : data)
                b = static_cast<std::uint8_t>(rng());
            for (auto* m : maps)
                ASSERT_TRUE(m->addItem(
                    SHAMapNodeType::TnAccountState, makeShamapitem(key, makeSlice(data))));
            keys.push_back(key);
        }
        else
        {
            std::uniform_int_distribution<std::size_t> pick(0, keys.size() - 1);
            auto const at = pick(rng);
            if (a < 8)
            {
                Blob data(len(rng));
                for (auto& b : data)
                    b = static_cast<std::uint8_t>(rng());
                for (auto* m : maps)
                {
                    ASSERT_TRUE(m->updateGiveItem(
                        SHAMapNodeType::TnAccountState, makeShamapitem(keys[at], makeSlice(data))));
                }
            }
            else
            {
                for (auto* m : maps)
                    ASSERT_TRUE(m->delItem(keys[at]));
                keys[at] = keys.back();
                keys.pop_back();
            }
        }
    }
}

}  // namespace

// Deferring the node writes leaves the hashes as they are and hands over exactly the nodes a
// synchronous flush stores.
TEST(SHAMapFlush, deferred_matches_synchronous)
{
    beast::Journal const j{TestSink::instance()};
    std::mt19937_64 rng{20261023};
    for (int trial = 0; trial < 20; ++trial)
    {
        TestNodeFamily f(j);
        SHAMap sync{SHAMapType::STATE, f};
        SHAMap deferred{SHAMapType::STATE, f};
        std::vector<UInt256> keys;
        std::vector<std::shared_ptr<SHAMap>> snapshots;
        for (int round = 0; round < 6; ++round)
        {
            mutate({&sync, &deferred}, keys, rng);
            auto const storedBefore = f.db().getStoreCount();
            auto const flushedSync = sync.flushDirty(NodeObjectType::AccountNode);
            auto const stored = f.db().getStoreCount() - storedBefore;

            node_store::Batch batch;
            auto const flushedDeferred = deferred.flushDirty(NodeObjectType::AccountNode, batch);
            EXPECT_EQ(f.db().getStoreCount() - storedBefore, stored);

            EXPECT_EQ(deferred.getHash(), sync.getHash());
            EXPECT_EQ(flushedDeferred, flushedSync);
            EXPECT_EQ(batch.size(), stored);
            std::set<UInt256> hashes;
            for (auto const& obj : batch)
            {
                EXPECT_EQ(obj->getType(), NodeObjectType::AccountNode);
                hashes.insert(obj->getHash());
                auto const inDb = f.db().fetchNodeObject(obj->getHash(), 0);
                ASSERT_TRUE(inDb);
                EXPECT_EQ(inDb->getData(), obj->getData());
            }
            EXPECT_EQ(hashes.size(), batch.size());

            // Share nodes with an immutable snapshot so the next round unshares them.
            snapshots.push_back(deferred.snapShot(false));
            snapshots.push_back(sync.snapShot(false));
        }
    }
}

}  // namespace xrpl::tests
