#include <xrpl/ledger/entries/AmendmentsEntry.h>

#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STVector256.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <set>
#include <vector>

namespace xrpl::test {

TEST(AmendmentsEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<AmendmentsEntry>(e, keylet::amendments(), "amendments()");
}

TEST(AmendmentsEntryTests, enabled_amendments_missing_entry)
{
    EntryTestEnv e;
    auto& av = e.apply();
    ASSERT_TRUE(av.exists(keylet::amendments()));

    // Remove the Amendments entry that the genesis ledger created.
    AmendmentsEntryW amendments(av);
    ASSERT_TRUE(amendments.exists());
    amendments.eraseFromView();
    ASSERT_FALSE(av.exists(keylet::amendments()));

    AmendmentsEntryW const missing(av);
    ASSERT_FALSE(missing.exists());
    EXPECT_TRUE(missing.enabledAmendments().empty());

    // A read-only entry adopting no SLE is missing as well.
    AmendmentsEntryR const missingRead(SLE::ConstPointer{}, e.read());
    ASSERT_FALSE(missingRead.exists());
    EXPECT_TRUE(missingRead.enabledAmendments().empty());
    EXPECT_TRUE(missingRead.majorityAmendments().empty());
}

TEST(AmendmentsEntryTests, enabled_amendments_without_field)
{
    EntryTestEnv e;
    auto& av = e.apply();

    AmendmentsEntryW amendments(av);
    ASSERT_TRUE(amendments.exists());
    ASSERT_FALSE(amendments.enabledAmendments().empty());

    amendments->makeFieldAbsent(sfAmendments);
    amendments.updateInView();
    ASSERT_FALSE(amendments->isFieldPresent(sfAmendments));

    EXPECT_TRUE(amendments.enabledAmendments().empty());

    AmendmentsEntryR const readBack(av);
    ASSERT_TRUE(readBack.exists());
    EXPECT_TRUE(readBack.enabledAmendments().empty());
}

TEST(AmendmentsEntryTests, enabled_amendments)
{
    EntryTestEnv e;
    auto& av = e.apply();

    std::vector<UInt256> const enabled{UInt256{1}, UInt256{2}, UInt256{3}};
    AmendmentsEntryW amendments(av);
    ASSERT_TRUE(amendments.exists());
    amendments->setFieldV256(sfAmendments, STVector256{enabled});
    amendments.updateInView();

    std::set<UInt256> const expected(enabled.begin(), enabled.end());
    EXPECT_EQ(amendments.enabledAmendments(), expected);

    AmendmentsEntryR const readBack(av);
    ASSERT_TRUE(readBack.exists());
    EXPECT_EQ(readBack.enabledAmendments(), expected);

    // The genesis ledger enables every testable amendment, and the read-only
    // entry over it reports exactly that set.
    AmendmentsEntryR const genesis(e.read());
    ASSERT_TRUE(genesis.exists());
    ASSERT_TRUE(genesis->isFieldPresent(sfAmendments));
    STVector256 const stored = genesis->getFieldV256(sfAmendments);
    std::set<UInt256> const genesisExpected(stored.begin(), stored.end());
    EXPECT_FALSE(genesisExpected.empty());
    EXPECT_EQ(genesis.enabledAmendments(), genesisExpected);
}

TEST(AmendmentsEntryTests, majority_amendments_missing_entry)
{
    EntryTestEnv e;
    auto& av = e.apply();

    AmendmentsEntryW amendments(av);
    ASSERT_TRUE(amendments.exists());
    amendments.eraseFromView();

    AmendmentsEntryW const missing(av);
    ASSERT_FALSE(missing.exists());
    EXPECT_TRUE(missing.majorityAmendments().empty());
}

TEST(AmendmentsEntryTests, majority_amendments_without_field)
{
    EntryTestEnv e;
    auto& av = e.apply();

    AmendmentsEntryW const amendments(av);
    ASSERT_TRUE(amendments.exists());
    ASSERT_FALSE(amendments->isFieldPresent(sfMajorities));

    EXPECT_TRUE(amendments.majorityAmendments().empty());

    AmendmentsEntryR const readOnly(e.read());
    ASSERT_TRUE(readOnly.exists());
    ASSERT_FALSE(readOnly->isFieldPresent(sfMajorities));
    EXPECT_TRUE(readOnly.majorityAmendments().empty());
}

TEST(AmendmentsEntryTests, majority_amendments)
{
    EntryTestEnv e;
    auto& av = e.apply();

    using TimePoint = NetClock::time_point;
    using Duration = TimePoint::duration;

    std::uint32_t const time1 = 779561310;
    std::uint32_t const time2 = 779561311;
    std::uint32_t const time3 = 800000000;

    STArray majorities(sfMajorities);
    for (auto const& [amendment, closeTime] :
         {std::pair{UInt256{11}, time1},
          std::pair{UInt256{12}, time2},
          std::pair{UInt256{13}, time3}})
    {
        STObject majority = STObject::makeInnerObject(sfMajority);
        majority.setFieldH256(sfAmendment, amendment);
        majority.setFieldU32(sfCloseTime, closeTime);
        majorities.pushBack(std::move(majority));
    }

    AmendmentsEntryW amendments(av);
    ASSERT_TRUE(amendments.exists());
    amendments->setFieldArray(sfMajorities, majorities);
    amendments.updateInView();

    std::map<UInt256, TimePoint> const expected{
        {UInt256{11}, TimePoint{Duration{time1}}},
        {UInt256{12}, TimePoint{Duration{time2}}},
        {UInt256{13}, TimePoint{Duration{time3}}},
    };
    EXPECT_EQ(amendments.majorityAmendments(), expected);

    AmendmentsEntryR const readBack(av);
    ASSERT_TRUE(readBack.exists());
    EXPECT_EQ(readBack.majorityAmendments(), expected);

    // Majority entries are independent of the enabled amendments list.
    EXPECT_FALSE(amendments.enabledAmendments().empty());
}

}  // namespace xrpl::test
