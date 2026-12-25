#include <xrpl/ledger/entries/LedgerHashesEntry.h>

#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STVector256.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <optional>
#include <vector>

namespace xrpl::test {

namespace {

// TxTest builds its ledgers without the skip lists that ledger closing
// maintains on the network, so create the recent skip list (keylet::skip())
// holding the given hashes, oldest first.
void
insertSkipList(ApplyView& av, std::vector<UInt256> const& hashes)
{
    LedgerHashesEntryW skipList(av);
    ASSERT_FALSE(skipList.exists());
    skipList.newSle();
    skipList->setFieldV256(sfHashes, STVector256{hashes});
    skipList.insertIntoView();
    ASSERT_TRUE(av.exists(keylet::skip()));
}

}  // namespace

TEST(LedgerHashesEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<LedgerHashesEntry>(e, keylet::skip(), "skip()");
}

TEST(LedgerHashesEntryTests, hash_at_missing_entry)
{
    EntryTestEnv e;
    auto& av = e.apply();

    // Absent from the start.
    ASSERT_FALSE(av.exists(keylet::skip()));
    LedgerHashesEntryW const absent(av);
    ASSERT_FALSE(absent.exists());
    EXPECT_EQ(absent.hashAt(0), std::nullopt);

    // Present, then erased.
    insertSkipList(av, {UInt256{1}, UInt256{2}});
    LedgerHashesEntryW skipList(av);
    ASSERT_TRUE(skipList.exists());
    ASSERT_EQ(skipList.hashAt(0), std::optional<UInt256>{UInt256{2}});
    skipList.eraseFromView();
    ASSERT_FALSE(av.exists(keylet::skip()));

    LedgerHashesEntryW const missing(av);
    ASSERT_FALSE(missing.exists());
    EXPECT_EQ(missing.hashAt(0), std::nullopt);
    EXPECT_EQ(missing.hashAt(1), std::nullopt);
}

TEST(LedgerHashesEntryTests, hash_at_out_of_range)
{
    EntryTestEnv e;
    auto& av = e.apply();

    insertSkipList(av, {UInt256{1}});
    LedgerHashesEntryW skipList(av);
    ASSERT_TRUE(skipList.exists());

    // An empty sfHashes vector has no slot at all, not even diff == 0.
    skipList->setFieldV256(sfHashes, STVector256{std::vector<UInt256>{}});
    skipList.updateInView();
    ASSERT_EQ(skipList->getFieldV256(sfHashes).size(), 0u);
    EXPECT_EQ(skipList.hashAt(0), std::nullopt);
    EXPECT_EQ(skipList.hashAt(1), std::nullopt);

    // diff == size is the first out-of-range slot.
    std::vector<UInt256> const hashes{UInt256{1}, UInt256{2}, UInt256{3}};
    skipList->setFieldV256(sfHashes, STVector256{hashes});
    skipList.updateInView();
    ASSERT_EQ(skipList->getFieldV256(sfHashes).size(), hashes.size());
    EXPECT_EQ(skipList.hashAt(hashes.size()), std::nullopt);
    EXPECT_EQ(skipList.hashAt(hashes.size() + 1), std::nullopt);
    EXPECT_EQ(skipList.hashAt(256), std::nullopt);
}

TEST(LedgerHashesEntryTests, hash_at)
{
    EntryTestEnv e;
    auto& av = e.apply();

    // Oldest first: h1, h2, h3, h4. Indexing is reversed, so diff counts back
    // from the most recent (last) hash: vec[vec.size() - diff - 1].
    std::vector<UInt256> const hashes{UInt256{1}, UInt256{2}, UInt256{3}, UInt256{4}};
    insertSkipList(av, hashes);
    LedgerHashesEntryW skipList(av);
    ASSERT_TRUE(skipList.exists());

    for (std::size_t diff = 0; diff < hashes.size(); ++diff)
    {
        std::optional<UInt256> const expected{hashes[hashes.size() - diff - 1]};
        EXPECT_EQ(skipList.hashAt(diff), expected) << "diff " << diff;
    }
    EXPECT_EQ(skipList.hashAt(0), std::optional<UInt256>{UInt256{4}});
    EXPECT_EQ(skipList.hashAt(3), std::optional<UInt256>{UInt256{1}});
    EXPECT_EQ(skipList.hashAt(hashes.size()), std::nullopt);

    LedgerHashesEntryR const readBack(av);
    ASSERT_TRUE(readBack.exists());
    for (std::size_t diff = 0; diff < hashes.size(); ++diff)
    {
        std::optional<UInt256> const expected{hashes[hashes.size() - diff - 1]};
        EXPECT_EQ(readBack.hashAt(diff), expected) << "diff " << diff;
    }

    // A single-element list only answers diff == 0.
    skipList->setFieldV256(sfHashes, STVector256{std::vector<UInt256>{UInt256{9}}});
    skipList.updateInView();
    EXPECT_EQ(skipList.hashAt(0), std::optional<UInt256>{UInt256{9}});
    EXPECT_EQ(skipList.hashAt(1), std::nullopt);
}

}  // namespace xrpl::test
