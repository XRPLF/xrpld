#include <tests/libxrpl/helpers/TestNodeFamily.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

/**
 * @brief Make a header for the loading constructor, with the given map roots.
 *
 * @param txHash The transaction map root. Zero means no transactions.
 * @param accountHash The state map root. Zero means an empty state.
 * @return The header, with its hash filled in.
 */
LedgerHeader
makeHeader(UInt256 const& txHash, UInt256 const& accountHash)
{
    LedgerHeader header;
    header.seq = 2;
    header.parentCloseTime = NetClock::time_point{};
    header.closeTime = NetClock::time_point{};
    header.closeTimeResolution = NetClock::duration{10};
    header.closeFlags = 0;
    header.txHash = txHash;
    header.accountHash = accountHash;
    header.hash = calculateLedgerHash(header);
    return header;
}

/**
 * @brief Whether the store holds the leaf of a one-item map.
 */
enum class Leaf {
    // The store holds the leaf, at a key that setup() does not read.
    Stored,
    // The store does not hold the leaf, at the key that setup() reads first.
    Missing,
};

/**
 * @brief Write a one-item map of the given type to the store of the family.
 *
 * A header can then name a root that fetchRoot() finds.
 *
 * @param family The family whose store receives the map's nodes.
 * @param type The map type to build. The item and node object types follow it.
 * @param leaf Whether the store also receives the leaf. Without it, a read of
 *        the item throws SHAMapMissingNode.
 * @return The root hash of the map, nonzero.
 */
UInt256
storeOneItemMap(tests::TestNodeFamily& family, SHAMapType type, Leaf leaf)
{
    bool const isState = type == SHAMapType::STATE;
    auto const objectType = isState ? NodeObjectType::AccountNode : NodeObjectType::TransactionNode;

    // The smallest payload a leaf accepts.
    std::vector<std::uint8_t> const data(kMinShaMapItemBytes, 1);

    SHAMap map{type, family};
    EXPECT_TRUE(map.addItem(
        isState ? SHAMapNodeType::TnAccountState : SHAMapNodeType::TnTransactionNm,
        makeShamapitem(
            leaf == Leaf::Stored ? UInt256{7} : keylet::amendments().key,
            Slice{data.data(), data.size()})));

    if (leaf == Leaf::Stored)
    {
        map.flushDirty(objectType);
        return map.getHash().asUInt256();
    }

    // getHash() computes the node hashes, so it runs before a node is stored.
    auto const rootHash = map.getHash().asUInt256();
    map.visitNodes([&](SHAMapTreeNode& node) {
        if (node.isInner())
        {
            Serializer s;
            node.serializeWithPrefix(s);
            family.db().store(objectType, std::move(s.modData()), node.getHash().asUInt256(), 0);
        }
        return true;
    });
    return rootHash;
}

/**
 * @brief How a header names one map root.
 */
enum class Root {
    // The header names no root, so there is nothing to fetch.
    Zero,
    // The header names a root that the store does not hold.
    Missing,
    // The header names a root that the store holds.
    Stored,
    // The header names a root that the store holds, in a map whose leaf the store does not hold.
    StoredWithoutLeaf,
};

/**
 * @brief Make the hash that a header names for one map root.
 *
 * @param family The family whose store receives the nodes of a stored map.
 * @param root How the header names the root.
 * @param type The type of the map that the root belongs to.
 * @return Zero, a hash that the store does not hold, or the root hash of a map
 *         that the store holds with or without its leaf.
 */
UInt256
makeRootHash(tests::TestNodeFamily& family, Root root, SHAMapType type)
{
    switch (root)
    {
        case Root::Zero:
            return UInt256{};
        case Root::Missing:
            // The store holds no node with the hash 1.
            return UInt256{1};
        case Root::Stored:
            return storeOneItemMap(family, type, Leaf::Stored);
        case Root::StoredWithoutLeaf:
            return storeOneItemMap(family, type, Leaf::Missing);
    }
    Throw<std::logic_error>("unknown root");
}

/**
 * @brief The roots that a header names, and the result that the loading constructor reports.
 */
struct LoadCase
{
    std::string_view name;
    Root txRoot;
    Root stateRoot;
    bool loaded;
};

constexpr auto kLoadCases = std::to_array<LoadCase>({
    {
        .name = "both_roots_missing",
        .txRoot = Root::Missing,
        .stateRoot = Root::Missing,
        .loaded = false,
    },
    // One missing root is sufficient, also when the header does not name the other root.
    {
        .name = "transaction_root_missing_and_state_root_zero",
        .txRoot = Root::Missing,
        .stateRoot = Root::Zero,
        .loaded = false,
    },
    {
        .name = "transaction_root_zero_and_state_root_missing",
        .txRoot = Root::Zero,
        .stateRoot = Root::Missing,
        .loaded = false,
    },
    // A map whose root is fetched stays unfrozen when the other root is missing.
    {
        .name = "transaction_root_missing_and_state_root_stored",
        .txRoot = Root::Missing,
        .stateRoot = Root::Stored,
        .loaded = false,
    },
    {
        .name = "transaction_root_stored_and_state_root_missing",
        .txRoot = Root::Stored,
        .stateRoot = Root::Missing,
        .loaded = false,
    },
    // A ledger that setup() cannot read stays unfrozen, also when the store holds both roots.
    {
        .name = "both_roots_stored_and_state_leaf_missing",
        .txRoot = Root::Stored,
        .stateRoot = Root::StoredWithoutLeaf,
        .loaded = false,
    },
    {
        .name = "both_roots_stored",
        .txRoot = Root::Stored,
        .stateRoot = Root::Stored,
        .loaded = true,
    },
    {
        .name = "both_roots_zero",
        .txRoot = Root::Zero,
        .stateRoot = Root::Zero,
        .loaded = true,
    },
});

}  // namespace

/**
 * @brief A fixture with an empty store and the rules to load a ledger from it.
 */
struct LedgerLoadTest : ::testing::TestWithParam<LoadCase>
{
    tests::TestNodeFamily family{beast::Journal{beast::Journal::getNullSink()}};
    std::unordered_set<UInt256, beast::Uhash<>> const presets;
};

TEST_P(LedgerLoadTest, freezes_the_ledger_only_when_loaded)
{
    auto const& testCase = GetParam();

    auto const txHash = makeRootHash(family, testCase.txRoot, SHAMapType::TRANSACTION);
    auto const accountHash = makeRootHash(family, testCase.stateRoot, SHAMapType::STATE);
    ASSERT_EQ(txHash.isNonZero(), testCase.txRoot != Root::Zero);
    ASSERT_EQ(accountHash.isNonZero(), testCase.stateRoot != Root::Zero);
    auto const header = makeHeader(txHash, accountHash);

    // The start value is the opposite of the expected one, to show that the constructor sets it.
    bool loaded = !testCase.loaded;
    Ledger const ledger{
        header, loaded, /*acquire=*/false, Rules{presets}, Fees{}, family, family.journal()};

    EXPECT_EQ(loaded, testCase.loaded);

    // The ledger and both of its maps are frozen only when the ledger is loaded.
    EXPECT_EQ(ledger.isImmutable(), testCase.loaded);
    EXPECT_EQ(ledger.txMap().isImmutable(), testCase.loaded);
    EXPECT_EQ(ledger.stateMap().isImmutable(), testCase.loaded);
}

INSTANTIATE_TEST_SUITE_P(
    LedgerLoad,
    LedgerLoadTest,
    ::testing::ValuesIn(kLoadCases),
    [](::testing::TestParamInfo<LoadCase> const& info) { return std::string{info.param.name}; });

}  // namespace xrpl::test
