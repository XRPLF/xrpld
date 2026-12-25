#include <xrpl/ledger/entries/AccountRootEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/CaptureSink.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/entries/SponsorshipEntry.h>
#include <xrpl/ledger/helpers/AccountRootHelpers.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/Rate.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/SponsorshipSet.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

// Every registered amendment, the same set TxTest enables by default.
FeatureBitset
registeredFeatures()
{
    std::vector<UInt256> feats;
    for ([[maybe_unused]] auto const& [name, supported] : allAmendments())
    {
        if (auto const f = getRegisteredFeature(name); f.has_value())
            feats.push_back(*f);
    }
    return FeatureBitset(feats);
}

// A plain (unsigned, unsponsored) transaction sent by account.
STTx
plainTx(AccountID const& account)
{
    return STTx(ttACCOUNT_SET, [&](STObject& obj) { obj.setAccountID(sfAccount, account); });
}

// A cosigned transaction sent by account whose reserve is sponsored by
// sponsor.
STTx
reserveSponsoredTx(AccountID const& account, AccountID const& sponsor)
{
    return STTx(ttACCOUNT_SET, [&](STObject& obj) {
        obj.setAccountID(sfAccount, account);
        obj.setAccountID(sfSponsor, sponsor);
        obj.setFieldU32(sfSponsorFlags, spfSponsorReserve);
        obj.setFieldObject(sfSponsorSignature, STObject::makeInnerObject(sfSponsorSignature));
    });
}

// A reserve-sponsored transaction that carries neither a sponsor signature
// nor, in these tests, a Sponsorship object.
STTx
unsignedSponsoredTx(AccountID const& account, AccountID const& sponsor)
{
    return STTx(ttACCOUNT_SET, [&](STObject& obj) {
        obj.setAccountID(sfAccount, account);
        obj.setAccountID(sfSponsor, sponsor);
        obj.setFieldU32(sfSponsorFlags, spfSponsorReserve);
    });
}

std::uint32_t
ownerCountOf(ReadView const& view, AccountID const& id)
{
    auto const sle = view.read(keylet::account(id));
    return sle ? sle->at(sfOwnerCount) : 0;
}

std::uint32_t
fieldOrZero(ReadView const& view, AccountID const& id, SF_UINT32 const& field)
{
    auto const sle = view.read(keylet::account(id));
    return sle ? sle->at(~field).value_or(0) : 0;
}

}  // namespace

TEST(AccountRootEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<AccountRootEntry>(e, keylet::account(e.alice.id()), "account(id)", e.alice.id());

    expectKeylet<AccountRootEntry>(
        e, keylet::account(Account("nobody").id()), "account(id) absent", Account("nobody").id());
}

TEST(AccountRootEntryTests, missing_entry)
{
    EntryTestEnv e;
    Account const nobody("nobody");

    AccountRootEntryR const r(nobody.id(), e.read());
    ASSERT_FALSE(r.exists());

    // Members that read the SLE assert that the entry exists and then throw
    // when there is no entry. The assert aborts a Debug build, so only a
    // build where XRPL_ASSERT is compiled out or routed to Antithesis's
    // non-fatal handler reaches the throw.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    EXPECT_THROW(std::ignore = r.reserve(), std::logic_error);
    EXPECT_THROW(std::ignore = r.ownerCount(), std::logic_error);
    EXPECT_THROW(std::ignore = r.ownerCount(3), std::logic_error);
#else
    EXPECT_DEATH(std::ignore = r.reserve(), "xrpl::AccountRootEntry::reserve : entry exists");
    EXPECT_DEATH(std::ignore = r.ownerCount(), "xrpl::AccountRootEntry::ownerCount : entry exists");
    EXPECT_DEATH(
        std::ignore = r.ownerCount(3), "xrpl::AccountRootEntry::ownerCount : entry exists");
#endif

    // Members with a documented default for a missing entry.
    EXPECT_FALSE(r.isPseudoAccount());
    EXPECT_EQ(r.xrpLiquid(0), XRPAmount{0});
    EXPECT_FALSE(r.isGlobalFrozen());
    EXPECT_EQ(r.transferRate(), kParityRate);
    EXPECT_EQ(r.checkDestinationAndTag(false), tecNO_DST);
    EXPECT_EQ(r.checkDestinationAndTag(true), tecNO_DST);

    STTx const tx = plainTx(nobody.id());
    ApplyViewContext const ctx{.view = e.apply(), .tx = tx};
    EXPECT_EQ(r.checkReserve(ctx, XRP(10'000), nullptr, ReserveAdjustment{}), tefINTERNAL);
    // The derived-sponsor overload resolves the sponsor through the entry
    // before it checks existence, so a missing entry asserts and then
    // throws.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    EXPECT_THROW(
        std::ignore = r.checkReserve(ctx, XRP(10'000), ReserveAdjustment{}), std::logic_error);
#else
    EXPECT_DEATH(
        std::ignore = r.checkReserve(ctx, XRP(10'000), ReserveAdjustment{}),
        "xrpl::getEffectiveTxReserveSponsor : accountSle exists and is account type");
#endif

    // The owner-count mutators assert and then do nothing.
    AccountRootEntryW missing(nobody.id(), e.apply());
    ASSERT_FALSE(missing.exists());
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    missing.increaseOwnerCount(1);
    EXPECT_FALSE(missing.exists());
    missing.decreaseOwnerCount(1);
    EXPECT_FALSE(missing.exists());
    missing.increaseOwnerCount(ctx, 1);
    EXPECT_FALSE(missing.exists());
#else
    EXPECT_DEATH(
        missing.increaseOwnerCount(1),
        "xrpl::AccountRootEntry::adjustOwnerCountSigned : valid account sle");
    EXPECT_DEATH(
        missing.decreaseOwnerCount(1),
        "xrpl::AccountRootEntry::adjustOwnerCountSigned : valid account sle");
    EXPECT_DEATH(
        missing.increaseOwnerCount(ctx, 1),
        "xrpl::AccountRootEntry::increaseOwnerCount : entry exists");
#endif
    EXPECT_EQ(e.apply().read(keylet::account(nobody.id())), nullptr);
}

TEST(AccountRootEntryTests, reserve_and_owner_count_without_sponsor)
{
    // Without featureSponsor the sponsored counts are ignored and the account
    // count is always 1.
    TxTest env{registeredFeatures() - featureSponsor};
    Account const alice{"alice"};
    env.createAccount(alice, XRP(10'000));
    ASSERT_FALSE(env.getClosedLedger().rules().enabled(featureSponsor));

    ApplyViewImpl av(&env.getClosedLedger(), TapNone);
    {
        auto const sle = av.peek(keylet::account(alice.id()));
        ASSERT_TRUE(sle);
        sle->at(sfOwnerCount) = 5;
        sle->at(sfSponsoredOwnerCount) = 2;
        sle->at(sfSponsoringOwnerCount) = 3;
        sle->at(sfSponsoringAccountCount) = 4;
        av.update(sle);
    }

    AccountRootEntryR const a(alice.id(), av);
    ASSERT_TRUE(a.exists());
    auto const& fees = av.fees();

    // ownerCount() applies the sponsored/sponsoring adjustment regardless of
    // featureSponsor: 5 - 2 + 3 = 6.
    EXPECT_EQ(a.ownerCount(), 6u);
    EXPECT_EQ(a.ownerCount(2), 8u);
    EXPECT_EQ(a.ownerCount(-3), 3u);
    // Underflow is clamped to zero.
    EXPECT_EQ(a.ownerCount(-6), 0u);

    EXPECT_EQ(a.reserve(), fees.accountReserve(5, 1));
    EXPECT_EQ(a.reserve({.ownerCountDelta = 2}), fees.accountReserve(7, 1));
    EXPECT_EQ(a.reserve({.ownerCountDelta = -5}), fees.accountReserve(0, 1));
    // Without featureSponsor, xrpLiquid ignores the sponsoring fields but
    // still uses the owner-count hook result.
    // xrpLiquid() uses owner - sponsored + sponsoring = 6 owner reserves and
    // 1 + SponsoringAccountCount = 5 account reserves.
    EXPECT_EQ(a.xrpLiquid(0), XRP(10'000) - fees.accountReserve(6, 5));
}

TEST(AccountRootEntryTests, reserve_with_sponsored_and_sponsoring_counts)
{
    EntryTestEnv e;
    ASSERT_TRUE(e.read().rules().enabled(featureSponsor));
    auto& av = e.apply();
    auto const& fees = av.fees();
    auto const base = fees.reserve;
    auto const inc = fees.increment;
    ASSERT_GT(base, XRPAmount{0});
    ASSERT_GT(inc, XRPAmount{0});

    auto setCounts = [&](AccountID const& id,
                         std::uint32_t owner,
                         std::uint32_t sponsored,
                         std::uint32_t sponsoring,
                         std::uint32_t sponsoringAccounts) {
        auto const sle = av.peek(keylet::account(id));
        ASSERT_TRUE(sle);
        sle->at(sfOwnerCount) = owner;
        sle->at(sfSponsoredOwnerCount) = sponsored;
        sle->at(sfSponsoringOwnerCount) = sponsoring;
        sle->at(sfSponsoringAccountCount) = sponsoringAccounts;
        av.update(sle);
    };

    // alice: 5 owned objects, 2 of them sponsored by someone else, and she
    // sponsors 3 objects and 1 account for others.
    setCounts(e.alice.id(), 5, 2, 3, 1);
    AccountRootEntryR const alice(e.alice.id(), av);

    // ownerCount = OwnerCount + adj - SponsoredOwnerCount + SponsoringOwnerCount
    EXPECT_EQ(alice.ownerCount(), 6u);
    EXPECT_EQ(alice.ownerCount(1), 7u);
    EXPECT_EQ(alice.ownerCount(-6), 0u);
    EXPECT_EQ(alice.ownerCount(-7), 0u);

    // account count = 1 + SponsoringAccountCount
    EXPECT_EQ(alice.reserve(), base * 2 + inc * 6);
    EXPECT_EQ(alice.reserve({.ownerCountDelta = 1}), base * 2 + inc * 7);
    EXPECT_EQ(alice.reserve({.accountCountDelta = 1}), base * 3 + inc * 6);
    EXPECT_EQ(alice.reserve({.accountCountDelta = -2}), inc * 6);
    EXPECT_EQ(alice.reserve({.ownerCountDelta = -6, .accountCountDelta = -1}), base * 1);

    // bob is itself sponsored by another account, so it does not pay its own
    // account reserve.
    setCounts(e.bob.id(), 4, 1, 0, 0);
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfSponsor) = e.carol.id();
        av.update(sle);
    }
    AccountRootEntryR const bob(e.bob.id(), av);
    EXPECT_EQ(bob.ownerCount(), 3u);
    EXPECT_EQ(bob.reserve(), inc * 3);
    EXPECT_EQ(bob.reserve({.accountCountDelta = 1}), base * 1 + inc * 3);
    EXPECT_EQ(bob.reserve({.ownerCountDelta = 2, .accountCountDelta = 2}), base * 2 + inc * 5);
}

TEST(AccountRootEntryTests, check_reserve_without_sponsor)
{
    EntryTestEnv e;
    auto& av = e.apply();
    auto const& fees = av.fees();
    {
        auto const sle = av.peek(keylet::account(e.alice.id()));
        sle->at(sfOwnerCount) = 2;
        av.update(sle);
    }
    AccountRootEntryR const alice(e.alice.id(), av);
    XRPAmount const reserve = fees.accountReserve(2, 1);
    ASSERT_EQ(alice.reserve(), reserve);

    STTx const tx = plainTx(e.alice.id());
    ApplyViewContext const ctx{.view = av, .tx = tx};

    // Explicit null sponsor: the account pays its own reserve.
    EXPECT_EQ(alice.checkReserve(ctx, reserve, nullptr, ReserveAdjustment{}), tesSUCCESS);
    EXPECT_EQ(
        alice.checkReserve(ctx, reserve - XRPAmount{1}, nullptr, ReserveAdjustment{}),
        tecINSUFFICIENT_RESERVE);
    // The caller's failure code is returned instead of the default.
    EXPECT_EQ(
        alice.checkReserve(
            ctx, reserve - XRPAmount{1}, nullptr, ReserveAdjustment{}, tecUNFUNDED_PAYMENT),
        tecUNFUNDED_PAYMENT);
    // The owner-count delta raises the reserve.
    EXPECT_EQ(
        alice.checkReserve(ctx, reserve, nullptr, ReserveAdjustment{.ownerCountDelta = 1}),
        tecINSUFFICIENT_RESERVE);
    EXPECT_EQ(
        alice.checkReserve(
            ctx, reserve + fees.increment, nullptr, ReserveAdjustment{.ownerCountDelta = 1}),
        tesSUCCESS);

    // Derived sponsor: an unsponsored transaction checks the account itself.
    EXPECT_EQ(alice.checkReserve(ctx, reserve, ReserveAdjustment{}), tesSUCCESS);
    EXPECT_EQ(
        alice.checkReserve(ctx, reserve - XRPAmount{1}, ReserveAdjustment{}),
        tecINSUFFICIENT_RESERVE);
}

TEST(AccountRootEntryTests, check_reserve_with_sponsor)
{
    EntryTestEnv e;
    auto& av = e.apply();
    // getTxReserveSponsorID() asserts through getCurrentTransactionRules(),
    // which is only set while a transaction is being applied. Set it the way
    // the transactor does, so the derived-sponsor calls below see the rules.
    CurrentTransactionRulesGuard const rulesGuard(av.rules());
    auto const& fees = av.fees();

    // bob sponsors; give him 3 owned objects and a balance below alice's.
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfOwnerCount) = 3;
        av.update(sle);
    }
    AccountRootEntryW bob(e.bob.id(), av);
    AccountRootEntryR const alice(e.alice.id(), av);
    ASSERT_TRUE(bob.exists());

    // bob's reserve after sponsoring one more object.
    ReserveAdjustment const oneMore{.ownerCountDelta = 1};
    XRPAmount const sponsorReserve = bob.reserve(oneMore);
    EXPECT_EQ(sponsorReserve, fees.accountReserve(4, 1));

    // Cosigned sponsorship: bob signs, there is no Sponsorship object.
    STTx const signed_ = STTx(ttACCOUNT_SET, [&](STObject& obj) {
        obj.setAccountID(sfAccount, e.alice.id());
        obj.setAccountID(sfSponsor, e.bob.id());
        obj.setFieldU32(sfSponsorFlags, spfSponsorReserve);
        obj.setFieldObject(sfSponsorSignature, STObject::makeInnerObject(sfSponsorSignature));
    });
    ApplyViewContext const signedCtx{.view = av, .tx = signed_};

    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{sponsorReserve};
        av.update(sle);
    }
    EXPECT_EQ(alice.checkReserve(signedCtx, XRPAmount{0}, &bob, oneMore), tesSUCCESS);
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{sponsorReserve - XRPAmount{1}};
        av.update(sle);
    }
    // The sponsor's balance, not the account's, decides.
    EXPECT_EQ(alice.checkReserve(signedCtx, XRP(10'000), &bob, oneMore), tecINSUFFICIENT_RESERVE);
    EXPECT_EQ(
        alice.checkReserve(signedCtx, XRP(10'000), &bob, oneMore, tecUNFUNDED_PAYMENT),
        tecUNFUNDED_PAYMENT);

    // Without a reserve delta, bob's reserve is one increment lower.
    EXPECT_EQ(bob.reserve(), fees.accountReserve(3, 1));
    EXPECT_EQ(alice.checkReserve(signedCtx, XRPAmount{0}, &bob, ReserveAdjustment{}), tesSUCCESS);

    // Derived sponsor from a reserve-sponsored transaction by alice.
    STTx const sponsored = reserveSponsoredTx(e.alice.id(), e.bob.id());
    ApplyViewContext const sponsoredCtx{.view = av, .tx = sponsored};
    EXPECT_EQ(alice.checkReserve(sponsoredCtx, XRP(10'000), oneMore), tecINSUFFICIENT_RESERVE);
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{XRP(10'000)};
        av.update(sle);
    }
    EXPECT_EQ(alice.checkReserve(sponsoredCtx, XRPAmount{0}, oneMore), tesSUCCESS);

    // A reserve sponsor only covers the transaction's own account: a
    // sponsored transaction by carol leaves alice on her own reserve.
    STTx const otherSponsored = reserveSponsoredTx(e.carol.id(), e.bob.id());
    ApplyViewContext const otherCtx{.view = av, .tx = otherSponsored};
    EXPECT_EQ(
        alice.checkReserve(otherCtx, alice.reserve() - XRPAmount{1}, ReserveAdjustment{}),
        tecINSUFFICIENT_RESERVE);
    EXPECT_EQ(alice.checkReserve(otherCtx, alice.reserve(), ReserveAdjustment{}), tesSUCCESS);
}

TEST(AccountRootEntryTests, check_reserve_with_prefunded_sponsorship)
{
    TxTest env;
    Account const alice{"alice"};
    Account const bob{"bob"};
    env.createAccount(alice, XRP(10'000));
    env.createAccount(bob, XRP(10'000));

    // bob prefunds a sponsorship for alice with room for 2 more objects.
    EXPECT_EQ(
        env.submit(
               transactions::SponsorshipSetBuilder{bob.id()}
                   .setSponsee(alice.id())
                   .setRemainingOwnerCountDelta(2),
               bob)
            .ter,
        tesSUCCESS);
    env.close();
    ASSERT_TRUE(env.getClosedLedger().read(keylet::sponsorship(bob.id(), alice.id())));

    ApplyViewImpl av(&env.getClosedLedger(), TapNone);
    // getTxReserveSponsorID() asserts through getCurrentTransactionRules(),
    // which is only set while a transaction is being applied. Set it the way
    // the transactor does, so the derived-sponsor calls below see the rules.
    CurrentTransactionRulesGuard const rulesGuard(av.rules());
    AccountRootEntryW bobEntry(bob.id(), av);
    AccountRootEntryR const aliceEntry(alice.id(), av);

    // Prefunded sponsorship: the transaction names the sponsor and carries no
    // sponsor signature.
    STTx const tx = unsignedSponsoredTx(alice.id(), bob.id());
    ApplyViewContext const ctx{.view = av, .tx = tx};

    EXPECT_EQ(
        aliceEntry.checkReserve(ctx, XRPAmount{0}, &bobEntry, {.ownerCountDelta = 2}), tesSUCCESS);
    EXPECT_EQ(
        aliceEntry.checkReserve(ctx, XRPAmount{0}, &bobEntry, {.ownerCountDelta = 3}),
        tecINSUFFICIENT_RESERVE);
    EXPECT_EQ(
        aliceEntry.checkReserve(
            ctx, XRPAmount{0}, &bobEntry, {.ownerCountDelta = 3}, tecNO_LINE_INSUF_RESERVE),
        tecNO_LINE_INSUF_RESERVE);
    // Derived-sponsor overload takes the same prefunded path.
    EXPECT_EQ(aliceEntry.checkReserve(ctx, XRPAmount{0}, {.ownerCountDelta = 2}), tesSUCCESS);
    EXPECT_EQ(
        aliceEntry.checkReserve(ctx, XRPAmount{0}, {.ownerCountDelta = 3}),
        tecINSUFFICIENT_RESERVE);
    // A delta of zero or less does not consult RemainingOwnerCount.
    EXPECT_EQ(
        aliceEntry.checkReserve(ctx, XRPAmount{0}, &bobEntry, {.ownerCountDelta = 0}), tesSUCCESS);

    // Prefunded budget exhausted and sponsor too poor: both fail.
    {
        auto const sle = av.peek(keylet::sponsorship(bob.id(), alice.id()));
        sle->at(sfRemainingOwnerCount) = 0;
        av.update(sle);
    }
    EXPECT_EQ(
        aliceEntry.checkReserve(ctx, XRPAmount{0}, &bobEntry, {.ownerCountDelta = 1}),
        tecINSUFFICIENT_RESERVE);
}

TEST(AccountRootEntryTests, owner_count_changes_without_sponsor_feature)
{
    TxTest env{registeredFeatures() - featureSponsor};
    Account const alice{"alice"};
    env.createAccount(alice, XRP(10'000));
    ApplyViewImpl av(&env.getClosedLedger(), TapNone);

    AccountRootEntryW a(alice.id(), av);
    a.increaseOwnerCount(3);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 3u);
    a.increaseOwnerCount(2);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 5u);
    a.decreaseOwnerCount(4);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 1u);
    // Underflow is clamped to zero, but only after confineOwnerCount()
    // asserts that no account ID was given, which aborts a Debug build.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    a.decreaseOwnerCount(2);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 0u);

    // A zero count asserts and changes nothing.
    a.increaseOwnerCount(4);
#else
    EXPECT_DEATH(a.decreaseOwnerCount(2), "xrpl::confineOwnerCount : id is not set");
    // The aborted call ran in a child process, so the count is still 1.
    EXPECT_EQ(ownerCountOf(av, alice.id()), 1u);

    // A zero count asserts and changes nothing.
    a.increaseOwnerCount(3);
#endif
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    a.increaseOwnerCount(0);
    a.decreaseOwnerCount(0);
#else
    EXPECT_DEATH(
        a.increaseOwnerCount(0),
        "xrpl::AccountRootEntry::increaseOwnerCount : count in signed delta range");
    EXPECT_DEATH(
        a.decreaseOwnerCount(0),
        "xrpl::AccountRootEntry::decreaseOwnerCount : count in signed delta range");
#endif
    EXPECT_EQ(ownerCountOf(av, alice.id()), 4u);
}

TEST(AccountRootEntryTests, owner_count_changes_with_sponsor)
{
    TxTest env;
    Account const alice{"alice"};
    Account const bob{"bob"};
    Account const carol{"carol"};
    env.createAccount(alice, XRP(10'000));
    env.createAccount(bob, XRP(10'000));
    env.createAccount(carol, XRP(10'000));
    EXPECT_EQ(
        env.submit(
               transactions::SponsorshipSetBuilder{bob.id()}
                   .setSponsee(alice.id())
                   .setRemainingOwnerCountDelta(5),
               bob)
            .ter,
        tesSUCCESS);
    env.close();

    ApplyViewImpl av(&env.getClosedLedger(), TapNone);
    ASSERT_EQ(
        env.getClosedLedger()
            .read(keylet::sponsorship(bob.id(), alice.id()))
            ->at(sfRemainingOwnerCount),
        5u);
    std::uint32_t const bobOwnerBefore = ownerCountOf(av, bob.id());

    AccountRootEntryW a(alice.id(), av);
    AccountRootEntryW bobEntry(bob.id(), av);

    // Unsponsored increase and decrease only touch alice's OwnerCount.
    a.increaseOwnerCount(2);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 2u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 0u);
    a.decreaseOwnerCount(1);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 1u);

    // Sponsored increase: alice's OwnerCount and SponsoredOwnerCount grow, and
    // so does bob's SponsoringOwnerCount. The Sponsorship's prefunded
    // RemainingOwnerCount is consumed.
    a.increaseOwnerCount(2, &bobEntry);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 3u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 2u);
    EXPECT_EQ(fieldOrZero(av, bob.id(), sfSponsoringOwnerCount), 2u);
    EXPECT_EQ(ownerCountOf(av, bob.id()), bobOwnerBefore);
    EXPECT_EQ(av.read(keylet::sponsorship(bob.id(), alice.id()))->at(sfRemainingOwnerCount), 3u);
    // alice pays for 3 - 2 = 1 object, bob pays for his own plus 2 sponsored.
    EXPECT_EQ(a.ownerCount(), 1u);
    EXPECT_EQ(bobEntry.ownerCount(), bobOwnerBefore + 2);

    // Sponsored decrease reverses the counts, but does not give the
    // prefunded RemainingOwnerCount back.
    a.decreaseOwnerCount(1, &bobEntry);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 2u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 1u);
    EXPECT_EQ(fieldOrZero(av, bob.id(), sfSponsoringOwnerCount), 1u);
    EXPECT_EQ(av.read(keylet::sponsorship(bob.id(), alice.id()))->at(sfRemainingOwnerCount), 3u);

    // Cosigned sponsorship without a Sponsorship object: the counts still
    // move on both accounts.
    AccountRootEntryW carolEntry(carol.id(), av);
    ASSERT_FALSE(av.exists(keylet::sponsorship(carol.id(), alice.id())));
    a.increaseOwnerCount(1, &carolEntry);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 3u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 2u);
    EXPECT_EQ(fieldOrZero(av, carol.id(), sfSponsoringOwnerCount), 1u);
    a.decreaseOwnerCount(1, &carolEntry);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 2u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 1u);
    EXPECT_EQ(fieldOrZero(av, carol.id(), sfSponsoringOwnerCount), 0u);
}

TEST(AccountRootEntryTests, owner_count_changes_with_derived_sponsor)
{
    TxTest env;
    Account const alice{"alice"};
    Account const bob{"bob"};
    env.createAccount(alice, XRP(10'000));
    env.createAccount(bob, XRP(10'000));
    ApplyViewImpl av(&env.getClosedLedger(), TapNone);
    // getTxReserveSponsorID() asserts through getCurrentTransactionRules(),
    // which is only set while a transaction is being applied. Set it the way
    // the transactor does, so the derived-sponsor calls below see the rules.
    CurrentTransactionRulesGuard const rulesGuard(av.rules());

    AccountRootEntryW a(alice.id(), av);

    // Unsponsored transaction: behaves like an unsponsored increase.
    STTx const plain = plainTx(alice.id());
    a.increaseOwnerCount(ApplyViewContext{.view = av, .tx = plain}, 2);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 2u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 0u);

    // Reserve-sponsored transaction: the sponsor is derived from the tx.
    STTx const sponsored = reserveSponsoredTx(alice.id(), bob.id());
    a.increaseOwnerCount(ApplyViewContext{.view = av, .tx = sponsored}, 3);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 5u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 3u);
    EXPECT_EQ(fieldOrZero(av, bob.id(), sfSponsoringOwnerCount), 3u);

    // A sponsored transaction sent by someone else does not sponsor alice.
    STTx const other = reserveSponsoredTx(bob.id(), alice.id());
    a.increaseOwnerCount(ApplyViewContext{.view = av, .tx = other}, 1);
    EXPECT_EQ(ownerCountOf(av, alice.id()), 6u);
    EXPECT_EQ(fieldOrZero(av, alice.id(), sfSponsoredOwnerCount), 3u);
    EXPECT_EQ(fieldOrZero(av, bob.id(), sfSponsoringOwnerCount), 3u);
}

TEST(AccountRootEntryTests, flags_and_transfer_rate)
{
    EntryTestEnv e;
    auto& av = e.apply();

    AccountRootEntryR before(e.alice.id(), av);
    EXPECT_FALSE(before.isGlobalFrozen());
    EXPECT_EQ(before.transferRate(), kParityRate);
    EXPECT_EQ(before.checkDestinationAndTag(false), tesSUCCESS);
    EXPECT_EQ(before.checkDestinationAndTag(true), tesSUCCESS);
    EXPECT_FALSE(before.isPseudoAccount());

    {
        auto const sle = av.peek(keylet::account(e.alice.id()));
        sle->setFlag(lsfGlobalFreeze | lsfRequireDestTag);
        sle->at(sfTransferRate) = 1'010'000'000;
        av.update(sle);
    }

    AccountRootEntryR const alice(e.alice.id(), av);
    EXPECT_TRUE(alice.isGlobalFrozen());
    EXPECT_EQ(alice.transferRate(), Rate{1'010'000'000});
    EXPECT_EQ(alice.checkDestinationAndTag(false), tecDST_TAG_NEEDED);
    EXPECT_EQ(alice.checkDestinationAndTag(true), tesSUCCESS);

    // Other accounts are unaffected.
    AccountRootEntryR const bob(e.bob.id(), av);
    EXPECT_FALSE(bob.isGlobalFrozen());
    EXPECT_EQ(bob.checkDestinationAndTag(false), tesSUCCESS);
}

TEST(AccountRootEntryTests, xrp_liquid_and_journal)
{
    EntryTestEnv e;
    auto& av = e.apply();
    auto const& fees = av.fees();
    {
        auto const sle = av.peek(keylet::account(e.alice.id()));
        sle->at(sfOwnerCount) = 3;
        av.update(sle);
    }

    AccountRootEntryR const alice(e.alice.id(), av);
    XRPAmount const reserve = fees.accountReserve(3, 1);
    EXPECT_EQ(alice.xrpLiquid(0), XRP(10'000) - reserve);
    EXPECT_EQ(alice.xrpLiquid(1), XRP(10'000) - fees.accountReserve(4, 1));
    EXPECT_EQ(alice.xrpLiquid(-3), XRP(10'000) - fees.accountReserve(0, 1));
    EXPECT_EQ(alice.xrpLiquid(-4), XRP(10'000) - fees.accountReserve(0, 1));

    // Balance below the reserve: nothing is liquid.
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{fees.reserve - XRPAmount{1}};
        av.update(sle);
    }
    AccountRootEntryR const bob(e.bob.id(), av);
    EXPECT_EQ(bob.xrpLiquid(0), XRPAmount{0});

    // The member logs to the journal the entry was built with.
    CaptureSink sink(beast::Severity::Trace);
    beast::Journal const j{sink};
    AccountRootEntryR const logged(e.alice.id(), av, j);
    EXPECT_EQ(logged.xrpLiquid(0), XRP(10'000) - reserve);
    std::string const messages = sink.messages();
    EXPECT_NE(messages.find("AccountRootEntry::xrpLiquid"), std::string::npos) << messages;
    EXPECT_NE(messages.find("ownerCount=3"), std::string::npos) << messages;

    // An entry built without a journal logs nothing to that sink.
    CaptureSink otherSink(beast::Severity::Trace);
    AccountRootEntryR const unlogged(e.alice.id(), av);
    EXPECT_EQ(unlogged.xrpLiquid(0), XRP(10'000) - reserve);
    EXPECT_TRUE(otherSink.messages().empty());
}

TEST(AccountRootEntryTests, view_handling)
{
    EntryTestEnv e;
    auto& av = e.apply();

    // A writable entry and a read-only entry over the same ApplyView share
    // the view's SLE, so the read-only entry sees unapplied changes.
    AccountRootEntryW w(e.alice.id(), av);
    AccountRootEntryR const rOverApply(e.alice.id(), av);
    AccountRootEntryR const rOverLedger(e.alice.id(), e.read());
    w.increaseOwnerCount(2);
    EXPECT_EQ(w.ownerCount(), 2u);
    EXPECT_EQ(rOverApply.ownerCount(), 2u);
    EXPECT_EQ(rOverLedger.ownerCount(), 0u);
    EXPECT_EQ(&w.applyView(), &av);
    EXPECT_EQ(&rOverApply.readView(), &av);
    EXPECT_EQ(&rOverLedger.readView(), &e.read());

    // Nothing reaches the ledger until the view is applied.
    EXPECT_EQ(ownerCountOf(e.read(), e.alice.id()), 0u);
}

TEST(AccountRootEntryTests, create_pseudo_account)
{
    EntryTestEnv e;
    auto& av = e.apply();
    UInt256 const ownerKey = e.someID();

    auto const created = AccountRootEntryW::createPseudoAccount(
        av, ownerKey, sfAMMID, beast::Journal{beast::Journal::getNullSink()});
    ASSERT_TRUE(created.has_value());
    auto const& pseudo = *created;
    EXPECT_TRUE(pseudo.exists());
    EXPECT_TRUE(pseudo.isPseudoAccount());
    EXPECT_EQ(pseudo->at(sfAMMID), ownerKey);
    EXPECT_EQ(pseudo->at(sfBalance), STAmount{});
    EXPECT_EQ(
        pseudo->at(sfFlags),
        static_cast<std::uint32_t>(lsfDisableMaster | lsfDefaultRipple | lsfDepositAuth));
    // With SingleAssetVault or LendingProtocol enabled, pseudo-accounts use
    // sequence 0.
    ASSERT_TRUE(
        av.rules().enabled(featureSingleAssetVault) || av.rules().enabled(featureLendingProtocol));
    EXPECT_EQ(pseudo->at(sfSequence), 0u);
    EXPECT_EQ(pseudo.key(), keylet::account(pseudo->at(sfAccount)).key);
    EXPECT_TRUE(av.exists(keylet::account(pseudo->at(sfAccount))));

    // A fresh pseudo-account owns nothing.
    EXPECT_EQ(pseudo.reserve(), av.fees().accountReserve(0, 1));
    EXPECT_EQ(pseudo.xrpLiquid(0), XRPAmount{0});

    // The same owner key resolves to the address that is now taken.
    auto const again = AccountRootEntryW::createPseudoAccount(
        av, ownerKey, sfAMMID, beast::Journal{beast::Journal::getNullSink()});
    // pseudoAccountAddress() tries further candidates derived from the same
    // owner key, so a second call succeeds with a different address.
    ASSERT_TRUE(again.has_value());
    EXPECT_NE(again->key(), pseudo.key());
    EXPECT_EQ((*again)->at(sfAMMID), ownerKey);
    EXPECT_TRUE(again->isPseudoAccount());

    // A different owner key gives a different pseudo-account.
    UInt256 const otherKey = e.read().header().hash;
    auto const other = AccountRootEntryW::createPseudoAccount(
        av, otherKey, sfAMMID, beast::Journal{beast::Journal::getNullSink()});
    ASSERT_TRUE(other.has_value());
    EXPECT_NE(other->key(), pseudo.key());
}

}  // namespace xrpl::test
