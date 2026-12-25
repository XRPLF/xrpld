#include <xrpl/ledger/entries/OracleEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/ledger/helpers/OracleHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol_autogen/transactions/OracleSet.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace xrpl::test {

namespace {

std::uint32_t
ownerCountOf(ReadView const& view, AccountID const& id)
{
    return view.read(keylet::account(id))->at(sfOwnerCount);
}

// A PriceDataSeries with n entries, XRP/<quote> with distinct quote assets.
STArray
series(std::size_t n)
{
    static char const* const kQuotes[] = {
        "USD", "EUR", "GBP", "JPY", "CHF", "CAD", "AUD", "NZD", "SEK", "NOK"};
    STArray arr;
    for (std::size_t i = 0; i < n; ++i)
    {
        STObject pd = STObject::makeInnerObject(sfPriceData);
        pd.setFieldCurrency(sfBaseAsset, STCurrency{sfBaseAsset, toCurrency("XRP")});
        pd.setFieldCurrency(sfQuoteAsset, STCurrency{sfQuoteAsset, toCurrency(kQuotes[i])});
        pd.setFieldU64(sfAssetPrice, 740 + i);
        pd.setFieldU8(sfScale, 1);
        arr.pushBack(std::move(pd));
    }
    return arr;
}

struct OracleEnv
{
    TxTest env;
    Account const alice{"alice"};
    static constexpr std::uint32_t kDocID = 7;

    OracleEnv()
    {
        env.createAccount(alice, XRP(10'000));
        // OracleSet rejects a ledger whose close time is less than
        // kMaxLastUpdateTimeDelta seconds after the Ripple epoch.
        env.advanceTime(std::chrono::hours{24});
        env.close();
    }

    void
    create(std::size_t n)
    {
        auto const sysNow = NetClock::to_sys(env.getClosedLedger().header().closeTime);
        auto const lastUpdate = static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(sysNow.time_since_epoch()).count());
        std::string const provider = "provider";
        std::string const assetClass = "currency";
        EXPECT_EQ(
            env.submit(
                   transactions::OracleSetBuilder{alice.id(), kDocID, lastUpdate, series(n)}
                       .setProvider(Slice(provider.data(), provider.size()))
                       .setAssetClass(Slice(assetClass.data(), assetClass.size())),
                   alice)
                .ter,
            tesSUCCESS);
        env.close();
    }

    [[nodiscard]] Keylet
    entry() const
    {
        return keylet::oracle(alice.id(), kDocID);
    }
};

}  // namespace

TEST(OracleEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<OracleEntry>(
        e,
        keylet::oracle(e.alice.id(), 7u),
        "oracle(account, documentID)",
        e.alice.id(),
        std::uint32_t{7});
}

TEST(OracleEntryTests, reserve_count)
{
    {
        OracleEnv o;
        o.create(1);
        auto const& ledger = o.env.getClosedLedger();
        OracleEntryR const oracle(o.alice.id(), OracleEnv::kDocID, ledger);
        ASSERT_TRUE(oracle.exists());
        ASSERT_EQ(oracle->getFieldArray(sfPriceDataSeries).size(), 1u);
        EXPECT_EQ(oracle.reserveCount(), kMinOracleReserveCount);
        EXPECT_EQ(ownerCountOf(ledger, o.alice.id()), kMinOracleReserveCount);
    }
    {
        // The threshold itself still costs the minimum.
        OracleEnv o;
        o.create(kOracleReserveCountThreshold);
        OracleEntryR const oracle(o.alice.id(), OracleEnv::kDocID, o.env.getClosedLedger());
        ASSERT_TRUE(oracle.exists());
        ASSERT_EQ(oracle->getFieldArray(sfPriceDataSeries).size(), kOracleReserveCountThreshold);
        EXPECT_EQ(oracle.reserveCount(), kMinOracleReserveCount);
        EXPECT_EQ(ownerCountOf(o.env.getClosedLedger(), o.alice.id()), kMinOracleReserveCount);
    }
    {
        // One more than the threshold costs the maximum.
        OracleEnv o;
        o.create(kOracleReserveCountThreshold + 1);
        OracleEntryR const oracle(o.alice.id(), OracleEnv::kDocID, o.env.getClosedLedger());
        ASSERT_TRUE(oracle.exists());
        ASSERT_EQ(
            oracle->getFieldArray(sfPriceDataSeries).size(), kOracleReserveCountThreshold + 1);
        EXPECT_EQ(oracle.reserveCount(), kMaxOracleReserveCount);
        EXPECT_EQ(ownerCountOf(o.env.getClosedLedger(), o.alice.id()), kMaxOracleReserveCount);
    }
}

TEST(OracleEntryTests, missing_entry_throws)
{
    EntryTestEnv e;
    OracleEntryR const r(e.alice.id(), 1, e.read());
    ASSERT_FALSE(r.exists());
    EXPECT_THROW(std::ignore = r.reserveCount(), std::logic_error);

    OracleEntryW w(e.alice.id(), 1, e.apply());
    ASSERT_FALSE(w.exists());
    // removeFromLedger checks exists() itself, marks the path UNREACHABLE
    // and reports tecINTERNAL. UNREACHABLE aborts a Debug build, so the
    // returned code is only checked where it is compiled out or routed to
    // Antithesis's non-fatal handler.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    EXPECT_EQ(w.removeFromLedger(), tecINTERNAL);
    EXPECT_FALSE(w.exists());
#else
    EXPECT_DEATH(
        (void)w.removeFromLedger(), "xrpl::OracleEntry::removeFromLedger : entry does not exist");
#endif
}

TEST(OracleEntryTests, remove_from_ledger)
{
    for (auto const& [n, expectedReserve] :
         {std::pair<std::size_t, std::uint32_t>{2, kMinOracleReserveCount},
          std::pair<std::size_t, std::uint32_t>{8, kMaxOracleReserveCount}})
    {
        OracleEnv o;
        o.create(n);
        auto const& ledger = o.env.getClosedLedger();
        auto const key = o.entry();
        ASSERT_TRUE(ledger.exists(key));
        ASSERT_EQ(ownerCountOf(ledger, o.alice.id()), expectedReserve);

        ApplyViewImpl av(&ledger, TapNone);
        OracleEntryW oracle(o.alice.id(), OracleEnv::kDocID, av);
        EXPECT_EQ(oracle.removeFromLedger(), tesSUCCESS);

        EXPECT_FALSE(oracle.exists());
        EXPECT_FALSE(av.exists(key));
        // Every reserve the oracle held is released.
        EXPECT_EQ(ownerCountOf(av, o.alice.id()), 0u);
        EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(o.alice.id())));
        EXPECT_TRUE(ledger.exists(key));
    }
}

TEST(OracleEntryTests, remove_from_ledger_bad_directory)
{
    OracleEnv o;
    o.create(2);
    auto const& ledger = o.env.getClosedLedger();
    auto const key = o.entry();

    ApplyViewImpl av(&ledger, TapNone);
    {
        auto const sle = av.peek(key);
        sle->at(sfOwnerNode) = sle->at(sfOwnerNode) + 1;
        av.update(sle);
    }
    OracleEntryW oracle(o.alice.id(), OracleEnv::kDocID, av);
    EXPECT_EQ(oracle.removeFromLedger(), tefBAD_LEDGER);
    EXPECT_TRUE(oracle.exists());
    EXPECT_TRUE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, o.alice.id()), kMinOracleReserveCount);
}

}  // namespace xrpl::test
