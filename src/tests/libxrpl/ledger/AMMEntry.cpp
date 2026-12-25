#include <xrpl/ledger/entries/AMMEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/IOU.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/Sandbox.h>
#include <xrpl/ledger/View.h>
#include <xrpl/ledger/entries/AccountRootEntry.h>
#include <xrpl/ledger/helpers/AMMHelpers.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/ledger/helpers/TokenHelpers.h>
#include <xrpl/protocol/AMMCore.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STIssue.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/protocol_autogen/transactions/TrustSet.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

namespace xrpl::test {

TEST(AMMEntryTests, constructors)
{
    EntryTestEnv e;

    Asset const xrp{xrpIssue()};
    Asset const usd{IOU("USD", e.alice).issue()};

    expectKeylet<AMMEntry>(e, keylet::amm(xrp, usd), "amm(asset, asset)", xrp, usd);

    expectKeylet<AMMEntry>(e, keylet::amm(e.someID()), "amm(UInt256)", e.someID());
}

namespace {

struct AMMEnv
{
    TxTest env;
    Account const gw{"gw"};
    Account const alice{"alice"};  // AMM creator and only LP
    Account const bob{"bob"};
    Account const carol{"carol"};
    IOU usd{"USD", gw};

    AMMEnv()
    {
        env.createAccount(gw, XRP(10'000), asfDefaultRipple);
        env.createAccount(alice, XRP(100'000));
        env.createAccount(bob, XRP(10'000));
        env.createAccount(carol, XRP(10'000));
        EXPECT_EQ(
            env.submit(
                   transactions::TrustSetBuilder{alice.id()}.setLimitAmount(usd.amount(1'000'000)),
                   alice)
                .ter,
            tesSUCCESS);
        env.close();
        EXPECT_EQ(
            env.submit(transactions::PaymentBuilder{gw.id(), alice.id(), usd.amount(10'000)}, gw)
                .ter,
            tesSUCCESS);
        env.close();
    }

    // alice creates an XRP/USD AMM with 10,000 XRP and 10,000 USD.
    // TxTest has no order book DB, so AMMCreate cannot be applied here (it
    // registers the new order books). Build the same ledger state AMMCreate
    // builds: pseudo-account, AMM entry, LP tokens for alice, and the pool
    // balances. The AMM is left in the open ledger, because TxTest::close()
    // rebuilds the ledger from the applied transactions only.
    void
    create(std::uint16_t tradingFee)
    {
        beast::Journal const j{beast::Journal::getNullSink()};
        Sandbox sb(&env.getOpenLedger(), TapNone);
        STAmount const amount = XRP(10'000);
        STAmount const amount2 = usd.amount(10'000);
        Keylet const ammKeylet = keylet::amm(amount.asset(), amount2.asset());

        auto maybeAccount = AccountRootEntryW::createPseudoAccount(sb, ammKeylet.key, sfAMMID, j);
        if (!maybeAccount)
        {
            ADD_FAILURE() << "pseudo-account creation failed";
            return;
        }
        auto const accountId = (**maybeAccount)[sfAccount];

        Issue const lptIss = ammLPTIssue(amount.asset(), amount2.asset(), accountId);
        STAmount const lpTokens = ammLPTokens(amount, amount2, lptIss);

        AMMEntryW ammEntry(ammKeylet, sb, j);
        ammEntry.newSle();
        ammEntry->setAccountID(sfAccount, accountId);
        ammEntry->setFieldAmount(sfLPTokenBalance, lpTokens);
        auto const& [asset1, asset2] = std::minmax(amount.asset(), amount2.asset());
        ammEntry->setFieldIssue(sfAsset, STIssue{sfAsset, asset1});
        ammEntry->setFieldIssue(sfAsset2, STIssue{sfAsset2, asset2});
        ammEntry.initializeFeeAuctionVote(alice.id(), lptIss, tradingFee);
        if (auto const ter = dirLink(sb, accountId, ammEntry.mutableRawSle()); !isTesSuccess(ter))
        {
            ADD_FAILURE() << "AMM owner directory link failed";
            return;
        }
        ammEntry.insertIntoView();

        if (!isTesSuccess(accountSend(sb, accountId, alice.id(), lpTokens, j)))
        {
            ADD_FAILURE() << "LP token send failed";
            return;
        }
        if (!isTesSuccess(
                accountSend(sb, alice.id(), accountId, amount, j, nullptr, WaiveTransferFee::Yes)))
        {
            ADD_FAILURE() << "XRP send failed";
            return;
        }
        if (!isTesSuccess(
                accountSend(sb, alice.id(), accountId, amount2, j, nullptr, WaiveTransferFee::Yes)))
        {
            ADD_FAILURE() << "USD send failed";
            return;
        }
        SLE::Pointer const sleRippleState =
            sb.peek(keylet::trustLine(accountId, amount2.asset().get<Issue>()));
        if (!sleRippleState)
        {
            ADD_FAILURE() << "AMM USD trust line missing";
            return;
        }
        sleRippleState->setFieldU32(sfFlags, sleRippleState->getFlags() | lsfAMMNode);
        sb.update(sleRippleState);

        sb.apply(env.getOpenLedger());
    }

    [[nodiscard]] Keylet
    entry() const
    {
        return keylet::amm(Asset{xrpIssue()}, usd.asset());
    }

    [[nodiscard]] AccountID
    ammAccount() const
    {
        return env.getOpenLedger().read(entry())->at(sfAccount);
    }
};

}  // namespace

TEST(AMMEntryTests, holds)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    ASSERT_TRUE(ledger.exists(a.entry()));

    AMMEntryR const amm(Asset{xrpIssue()}, a.usd.asset(), ledger);
    ASSERT_TRUE(amm.exists());
    STAmount const lpt = ledger.read(a.entry())->at(sfLPTokenBalance);

    // Both assets omitted: read from the AMM.
    {
        auto const res = amm.holds(
            std::nullopt,
            std::nullopt,
            FreezeHandling::ZeroIfFrozen,
            AuthHandling::ZeroIfUnauthorized);
        ASSERT_TRUE(res.has_value());
        auto const [amt1, amt2, lp] = *res;
        EXPECT_EQ(amt1, XRP(10'000));
        EXPECT_EQ(amt2, a.usd.amount(10'000));
        EXPECT_EQ(lp, lpt);
    }
    // One asset given: the other is read from the AMM, and the order follows
    // the given asset.
    {
        auto const res = amm.holds(
            a.usd.asset(), std::nullopt, FreezeHandling::IgnoreFreeze, AuthHandling::IgnoreAuth);
        ASSERT_TRUE(res.has_value());
        auto const [amt1, amt2, lp] = *res;
        EXPECT_EQ(amt1, a.usd.amount(10'000));
        EXPECT_EQ(amt2, XRP(10'000));
        EXPECT_EQ(lp, lpt);
    }
    {
        auto const res = amm.holds(
            Asset{xrpIssue()},
            std::nullopt,
            FreezeHandling::IgnoreFreeze,
            AuthHandling::IgnoreAuth);
        ASSERT_TRUE(res.has_value());
        auto const [amt1, amt2, lp] = *res;
        EXPECT_EQ(amt1, XRP(10'000));
        EXPECT_EQ(amt2, a.usd.amount(10'000));
    }
    // Both assets given, in either order.
    {
        auto const res = amm.holds(
            a.usd.asset(),
            Asset{xrpIssue()},
            FreezeHandling::ZeroIfFrozen,
            AuthHandling::ZeroIfUnauthorized);
        ASSERT_TRUE(res.has_value());
        auto const [amt1, amt2, lp] = *res;
        EXPECT_EQ(amt1, a.usd.amount(10'000));
        EXPECT_EQ(amt2, XRP(10'000));
    }
    // Assets that are not this AMM's pair. holds() marks both paths
    // UNREACHABLE, which aborts a Debug build, and returns
    // tecAMM_INVALID_TOKENS where UNREACHABLE is compiled out or routed to
    // Antithesis's non-fatal handler.
    {
        Asset const eur{IOU("EUR", a.gw).issue()};
        auto const invalidPair = [&] {
            return amm.holds(
                Asset{xrpIssue()},
                eur,
                FreezeHandling::ZeroIfFrozen,
                AuthHandling::ZeroIfUnauthorized);
        };
        auto const invalidSingle = [&] {
            return amm.holds(
                eur, std::nullopt, FreezeHandling::ZeroIfFrozen, AuthHandling::ZeroIfUnauthorized);
        };
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
        auto const res = invalidPair();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), tecAMM_INVALID_TOKENS);

        auto const single = invalidSingle();
        ASSERT_FALSE(single.has_value());
        EXPECT_EQ(single.error(), tecAMM_INVALID_TOKENS);
#else
        EXPECT_DEATH((void)invalidPair(), "xrpl::AMMEntry::holds : invalid optAsset1 or optAsset2");
        EXPECT_DEATH((void)invalidSingle(), "xrpl::AMMEntry::holds : invalid asset");
#endif
    }
}

TEST(AMMEntryTests, lp_holds)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    AMMEntryR const amm(Asset{xrpIssue()}, a.usd.asset(), ledger);
    STAmount const lpt = ledger.read(a.entry())->at(sfLPTokenBalance);
    ASSERT_GT(lpt, (STAmount{lpt.asset(), 0}));

    // The creator holds all LP tokens.
    EXPECT_EQ(amm.lpHolds(a.alice.id()), lpt);
    // Accounts without an LP trust line hold nothing.
    EXPECT_EQ(amm.lpHolds(a.bob.id()), (STAmount{lpt.asset(), 0}));
    EXPECT_EQ(amm.lpHolds(a.carol.id()), (STAmount{lpt.asset(), 0}));

    // A frozen LP trust line is reported as zero.
    ApplyViewImpl av(&ledger, TapNone);
    auto const ammAccount = a.ammAccount();
    auto const lineKey = keylet::trustLine(a.alice.id(), ammAccount, lpt.get<Issue>().currency);
    {
        auto const sle = av.peek(lineKey);
        ASSERT_TRUE(sle);
        // The issuer (the AMM account) freezes the line.
        sle->setFlag(ammAccount > a.alice.id() ? lsfHighFreeze : lsfLowFreeze);
        av.update(sle);
    }
    AMMEntryR const frozen(Asset{xrpIssue()}, a.usd.asset(), av);
    EXPECT_EQ(frozen.lpHolds(a.alice.id()), (STAmount{lpt.asset(), 0}));
    // The closed ledger is unaffected.
    EXPECT_EQ(amm.lpHolds(a.alice.id()), lpt);
}

TEST(AMMEntryTests, trading_fee)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    AMMEntryR const amm(Asset{xrpIssue()}, a.usd.asset(), ledger);
    ASSERT_TRUE(amm.exists());
    ASSERT_EQ(amm->at(sfTradingFee), 500);

    // The creator holds the auction slot, so it pays the discounted fee.
    EXPECT_EQ(amm.tradingFee(a.alice.id()), 50);
    // Anyone else pays the full fee.
    EXPECT_EQ(amm.tradingFee(a.bob.id()), 500);

    ApplyViewImpl av(&ledger, TapNone);
    auto const key = a.entry();
    AMMEntryR const inView(Asset{xrpIssue()}, a.usd.asset(), av);
    auto const parentClose =
        static_cast<std::uint32_t>(ledger.header().parentCloseTime.time_since_epoch().count());

    // An authorized account in the slot also gets the discount.
    {
        auto const sle = av.peek(key);
        STObject& slot = sle->peekFieldObject(sfAuctionSlot);
        STArray auth;
        STObject acct = STObject::makeInnerObject(sfAuthAccount);
        acct.setAccountID(sfAccount, a.bob.id());
        auth.pushBack(std::move(acct));
        slot.setFieldArray(sfAuthAccounts, auth);
        av.update(sle);
    }
    EXPECT_EQ(inView.tradingFee(a.bob.id()), 50);
    EXPECT_EQ(inView.tradingFee(a.carol.id()), 500);

    // Once the slot expires, everyone pays the full fee.
    {
        auto const sle = av.peek(key);
        STObject& slot = sle->peekFieldObject(sfAuctionSlot);
        slot.setFieldU32(sfExpiration, parentClose);
        av.update(sle);
    }
    EXPECT_EQ(inView.tradingFee(a.alice.id()), 500);
    EXPECT_EQ(inView.tradingFee(a.bob.id()), 500);

    // The closed ledger still has the unexpired slot.
    EXPECT_EQ(amm.tradingFee(a.alice.id()), 50);
}

TEST(AMMEntryTests, initialize_fee_auction_vote)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    ApplyViewImpl av(&ledger, TapNone);
    auto const key = a.entry();
    Asset const lptAsset = ledger.read(key)->at(sfLPTokenBalance).asset();

    AMMEntryW amm(Asset{xrpIssue()}, a.usd.asset(), av);
    ASSERT_TRUE(amm.exists());
    // Start from a slot with stale authorized accounts.
    {
        auto const sle = av.peek(key);
        STObject& slot = sle->peekFieldObject(sfAuctionSlot);
        STArray auth;
        STObject acct = STObject::makeInnerObject(sfAuthAccount);
        acct.setAccountID(sfAccount, a.carol.id());
        auth.pushBack(std::move(acct));
        slot.setFieldArray(sfAuthAccounts, auth);
        av.update(sle);
    }

    amm.initializeFeeAuctionVote(a.bob.id(), lptAsset, 1'000);

    EXPECT_EQ(amm->at(sfTradingFee), 1'000);
    auto const& votes = amm->getFieldArray(sfVoteSlots);
    ASSERT_EQ(votes.size(), 1u);
    EXPECT_EQ(votes[0].at(sfAccount), a.bob.id());
    EXPECT_EQ(votes[0].at(sfVoteWeight), kVoteWeightScaleFactor);
    EXPECT_EQ(votes[0].at(sfTradingFee), 1'000);

    auto const& slot = static_cast<STObject const&>(amm->peekAtField(sfAuctionSlot));
    EXPECT_EQ(slot.at(~sfAccount), a.bob.id());
    EXPECT_EQ(slot.at(sfDiscountedFee), 1'000 / kAuctionSlotDiscountedFeeFraction);
    auto const parentClose =
        static_cast<std::uint32_t>(av.header().parentCloseTime.time_since_epoch().count());
    EXPECT_EQ(slot.at(~sfExpiration), parentClose + kTotalTimeSlotSecs);
    EXPECT_EQ(slot.at(sfPrice), (STAmount{lptAsset, 0}));
    // fixCleanup3_2_0 clears stale authorized accounts.
    ASSERT_TRUE(av.rules().enabled(fixCleanup3_2_0));
    EXPECT_FALSE(slot.isFieldPresent(sfAuthAccounts));

    // The new slot owner gets the discount, the old one does not.
    AMMEntryR const r(Asset{xrpIssue()}, a.usd.asset(), av);
    EXPECT_EQ(r.tradingFee(a.bob.id()), 100);
    EXPECT_EQ(r.tradingFee(a.alice.id()), 1'000);

    // A zero fee removes the fee fields.
    amm.initializeFeeAuctionVote(a.carol.id(), lptAsset, 0);
    EXPECT_FALSE(amm->isFieldPresent(sfTradingFee));
    auto const& slot0 = static_cast<STObject const&>(amm->peekAtField(sfAuctionSlot));
    EXPECT_FALSE(slot0.isFieldPresent(sfDiscountedFee));
    EXPECT_EQ(slot0.at(~sfAccount), a.carol.id());
    auto const& votes0 = amm->getFieldArray(sfVoteSlots);
    ASSERT_EQ(votes0.size(), 1u);
    EXPECT_EQ(votes0[0].at(sfAccount), a.carol.id());
    EXPECT_FALSE(votes0[0].isFieldPresent(sfTradingFee));
}

TEST(AMMEntryTests, verify_and_adjust_lp_token_balance)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    ApplyViewImpl av(&ledger, TapNone);
    STAmount const lpt = ledger.read(a.entry())->at(sfLPTokenBalance);

    AMMEntryW amm(Asset{xrpIssue()}, a.usd.asset(), av);
    ASSERT_TRUE(amm.exists());

    // alice is the only LP. A balance within 0.1% is accepted and stored.
    STAmount const close = lpt - STAmount{lpt.asset(), 1};
    auto const ok = amm.verifyAndAdjustLPTokenBalance(close, a.alice.id());
    ASSERT_TRUE(ok.has_value());
    EXPECT_TRUE(*ok);
    EXPECT_EQ(amm->at(sfLPTokenBalance), close);

    // A balance outside the tolerance is rejected and leaves the entry alone.
    STAmount const far = divide(lpt, STAmount{lpt.asset(), 2}, lpt.asset());
    auto const bad = amm.verifyAndAdjustLPTokenBalance(far, a.alice.id());
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error(), tecAMM_INVALID_TOKENS);
    EXPECT_EQ(amm->at(sfLPTokenBalance), close);

    // An account that holds no LP tokens is not the only LP... it holds
    // none, so it is not the only provider and nothing is adjusted.
    auto const none = amm.verifyAndAdjustLPTokenBalance(STAmount{lpt.asset(), 0}, a.bob.id());
    ASSERT_TRUE(none.has_value());
    EXPECT_TRUE(*none);
    EXPECT_EQ(amm->at(sfLPTokenBalance), close);
}

TEST(AMMEntryTests, delete_account)
{
    AMMEnv a;
    a.create(500);
    auto const& ledger = a.env.getOpenLedger();
    auto const key = a.entry();
    auto const ammAccount = a.ammAccount();

    // Drain the pool. AMMWithdraw cannot be applied in TxTest (no order book
    // DB), so move the assets back the way a full withdrawal does: alice
    // returns all LP tokens to the AMM account, and the AMM account returns
    // both pool assets to alice.
    STAmount const lpt = ledger.read(key)->at(sfLPTokenBalance);
    {
        beast::Journal const j{beast::Journal::getNullSink()};
        Sandbox sb(&a.env.getOpenLedger(), TapNone);
        EXPECT_EQ(accountSend(sb, a.alice.id(), ammAccount, lpt, j), tesSUCCESS);
        EXPECT_EQ(accountSend(sb, ammAccount, a.alice.id(), XRP(10'000), j), tesSUCCESS);
        EXPECT_EQ(
            accountSend(
                sb,
                ammAccount,
                a.alice.id(),
                a.usd.amount(10'000),
                j,
                nullptr,
                WaiveTransferFee::Yes),
            tesSUCCESS);
        auto const sle = sb.peek(key);
        ASSERT_TRUE(sle);
        sle->setFieldAmount(sfLPTokenBalance, STAmount{lpt.asset(), 0});
        sb.update(sle);
        sb.apply(a.env.getOpenLedger());
    }
    auto const& drained = a.env.getOpenLedger();
    ASSERT_TRUE(drained.exists(key));
    EXPECT_EQ(drained.read(key)->at(sfLPTokenBalance), (STAmount{lpt.asset(), 0}));

    ApplyViewImpl av(&drained, TapNone);
    ASSERT_TRUE(av.exists(keylet::account(ammAccount)));
    AMMEntryW amm(Asset{xrpIssue()}, a.usd.asset(), av);
    EXPECT_EQ(amm.deleteAccount(), tesSUCCESS);

    EXPECT_FALSE(amm.exists());
    EXPECT_FALSE(av.exists(key));
    EXPECT_FALSE(av.exists(keylet::account(ammAccount)));
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(ammAccount)));
    // The drained ledger still has the AMM.
    EXPECT_TRUE(drained.exists(key));
}

}  // namespace xrpl::test
