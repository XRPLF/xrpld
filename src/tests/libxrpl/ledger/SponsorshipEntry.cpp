#include <xrpl/ledger/entries/SponsorshipEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/SponsorshipSet.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

namespace xrpl::test {

TEST(SponsorshipEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<SponsorshipEntry>(
        e,
        keylet::sponsorship(e.alice.id(), e.bob.id()),
        "sponsorship(sponsor, sponsee)",
        e.alice.id(),
        e.bob.id());

    // Sponsor and sponsee are both AccountIDs, so the assertion above only
    // has teeth if their order matters.
    EXPECT_NE(
        keylet::sponsorship(e.alice.id(), e.bob.id()).key,
        keylet::sponsorship(e.bob.id(), e.alice.id()).key);
}

namespace {

std::uint32_t
ownerCountOf(ReadView const& view, AccountID const& id)
{
    return view.read(keylet::account(id))->at(sfOwnerCount);
}

XRPAmount
balanceOf(ReadView const& view, AccountID const& id)
{
    return view.read(keylet::account(id))->at(sfBalance).xrp();
}

struct SponsorshipEnv
{
    TxTest env;
    Account const sponsor{"sponsor"};
    Account const sponsee{"sponsee"};

    SponsorshipEnv()
    {
        env.createAccount(sponsor, XRP(10'000));
        env.createAccount(sponsee, XRP(10'000));
    }

    // sponsor creates a Sponsorship for sponsee.
    void
    create(std::optional<std::int32_t> ownerCount, std::optional<XRPAmount> fee)
    {
        transactions::SponsorshipSetBuilder tx{sponsor.id()};
        tx.setSponsee(sponsee.id());
        if (ownerCount)
            tx.setRemainingOwnerCountDelta(*ownerCount);
        if (fee)
            tx.setFeeAmountDelta(STAmount{*fee});
        EXPECT_EQ(env.submit(tx, sponsor).ter, tesSUCCESS);
        env.close();
    }

    [[nodiscard]] Keylet
    entry() const
    {
        return keylet::sponsorship(sponsor.id(), sponsee.id());
    }
};

}  // namespace

TEST(SponsorshipEntryTests, missing_entry)
{
    EntryTestEnv e;
    SponsorshipEntryR const missing(e.alice.id(), e.bob.id(), e.read());
    ASSERT_FALSE(missing.exists());

    // A missing entry counts as zero.
    EXPECT_EQ(missing.totalRemainingOwnerCount(std::nullopt), 0);
    EXPECT_EQ(missing.totalRemainingOwnerCount(3), 3);
    EXPECT_EQ(missing.totalRemainingOwnerCount(-3), -3);

    // Object creation needs a positive delta when one is given.
    EXPECT_FALSE(missing.hasBudget(std::nullopt, std::nullopt));
    EXPECT_FALSE(missing.hasBudget(STAmount{XRPAmount{0}}, std::nullopt));
    EXPECT_FALSE(missing.hasBudget(STAmount{XRP(-1)}, std::nullopt));
    EXPECT_FALSE(missing.hasBudget(std::nullopt, 0));
    EXPECT_FALSE(missing.hasBudget(std::nullopt, -1));
    EXPECT_FALSE(missing.hasBudget(STAmount{XRP(-1)}, 5));
    EXPECT_FALSE(missing.hasBudget(STAmount{XRP(5)}, -1));
    EXPECT_TRUE(missing.hasBudget(STAmount{XRP(1)}, std::nullopt));
    EXPECT_TRUE(missing.hasBudget(std::nullopt, 1));
    EXPECT_TRUE(missing.hasBudget(STAmount{XRP(1)}, 1));
}

TEST(SponsorshipEntryTests, total_remaining_owner_count)
{
    SponsorshipEnv s;
    s.create(5, std::nullopt);
    auto const& ledger = s.env.getClosedLedger();
    ASSERT_TRUE(ledger.exists(s.entry()));
    ASSERT_EQ(ledger.read(s.entry())->at(sfRemainingOwnerCount), 5u);

    SponsorshipEntryR const sp(s.sponsor.id(), s.sponsee.id(), ledger);
    ASSERT_TRUE(sp.exists());
    EXPECT_EQ(sp.totalRemainingOwnerCount(std::nullopt), 5);
    EXPECT_EQ(sp.totalRemainingOwnerCount(2), 7);
    EXPECT_EQ(sp.totalRemainingOwnerCount(-5), 0);
    // Signed arithmetic: going below zero gives a negative result instead of
    // wrapping around.
    EXPECT_EQ(sp.totalRemainingOwnerCount(-6), -1);
    EXPECT_EQ(
        sp.totalRemainingOwnerCount(std::numeric_limits<std::int32_t>::min()),
        5 + static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()));
}

TEST(SponsorshipEntryTests, has_budget)
{
    {
        // Owner-count budget only.
        SponsorshipEnv s;
        s.create(2, std::nullopt);
        SponsorshipEntryR const sp(s.sponsor.id(), s.sponsee.id(), s.env.getClosedLedger());
        ASSERT_TRUE(sp.exists());
        EXPECT_TRUE(sp.hasBudget(std::nullopt, std::nullopt));
        EXPECT_TRUE(sp.hasBudget(std::nullopt, -1));
        EXPECT_FALSE(sp.hasBudget(std::nullopt, -2));
        EXPECT_FALSE(sp.hasBudget(STAmount{XRPAmount{0}}, -2));
        // An existing object may take a negative fee delta.
        EXPECT_FALSE(sp.hasBudget(STAmount{XRP(-1)}, -2));
        EXPECT_TRUE(sp.hasBudget(STAmount{XRP(1)}, -2));
    }
    {
        // Fee budget only.
        SponsorshipEnv s;
        s.create(std::nullopt, XRP(10));
        auto const& ledger = s.env.getClosedLedger();
        ASSERT_EQ(ledger.read(s.entry())->at(sfFeeAmount), XRP(10));
        SponsorshipEntryR const sp(s.sponsor.id(), s.sponsee.id(), ledger);
        ASSERT_TRUE(sp.exists());
        EXPECT_TRUE(sp.hasBudget(std::nullopt, std::nullopt));
        EXPECT_TRUE(sp.hasBudget(XRP(10) * -1 + XRP(1), std::nullopt));
        EXPECT_FALSE(sp.hasBudget(STAmount{XRP(-10)}, std::nullopt));
        EXPECT_FALSE(sp.hasBudget(STAmount{XRP(-11)}, std::nullopt));
        EXPECT_FALSE(sp.hasBudget(STAmount{XRP(-10)}, -1));
    }
}

TEST(SponsorshipEntryTests, decrement_prefunded_reserve_count)
{
    SponsorshipEnv s;
    s.create(3, std::nullopt);
    auto const& ledger = s.env.getClosedLedger();

    ApplyViewImpl av(&ledger, TapNone);
    SponsorshipEntryW sp(s.sponsor.id(), s.sponsee.id(), av);
    ASSERT_TRUE(sp.exists());

    EXPECT_EQ(sp.decrementPrefundedReserveCount(0), tesSUCCESS);
    EXPECT_EQ(sp->at(sfRemainingOwnerCount), 3u);

    EXPECT_EQ(sp.decrementPrefundedReserveCount(2), tesSUCCESS);
    EXPECT_EQ(sp->at(sfRemainingOwnerCount), 1u);
    EXPECT_EQ(av.read(s.entry())->at(sfRemainingOwnerCount), 1u);

    // More than remains: internal error, count unchanged. The path is
    // marked UNREACHABLE, which aborts a Debug build, so the returned code
    // is only checked where it is compiled out or routed to Antithesis's
    // non-fatal handler.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    EXPECT_EQ(sp.decrementPrefundedReserveCount(2), tefINTERNAL);
#else
    EXPECT_DEATH(
        (void)sp.decrementPrefundedReserveCount(2),
        "xrpl::SponsorshipEntry::decrementPrefundedReserveCount : invalid reserve count");
#endif
    EXPECT_EQ(sp->at(sfRemainingOwnerCount), 1u);

    EXPECT_EQ(sp.decrementPrefundedReserveCount(1), tesSUCCESS);
    EXPECT_EQ(sp->at(sfRemainingOwnerCount), 0u);

    // The closed ledger is untouched.
    EXPECT_EQ(ledger.read(s.entry())->at(sfRemainingOwnerCount), 3u);
}

TEST(SponsorshipEntryTests, remove_from_ledger)
{
    SponsorshipEnv s;
    s.create(4, XRP(25));
    auto const& ledger = s.env.getClosedLedger();
    auto const key = s.entry();
    ASSERT_TRUE(ledger.exists(key));
    ASSERT_EQ(ledger.read(key)->at(sfFeeAmount), XRP(25));

    ApplyViewImpl av(&ledger, TapNone);
    std::uint32_t const sponsorOwner = ownerCountOf(av, s.sponsor.id());
    std::uint32_t const sponseeOwner = ownerCountOf(av, s.sponsee.id());
    XRPAmount const sponsorBalance = balanceOf(av, s.sponsor.id());
    ASSERT_EQ(sponsorOwner, 1u);
    ASSERT_FALSE(dirIsEmpty(av, keylet::ownerDir(s.sponsor.id())));
    ASSERT_FALSE(dirIsEmpty(av, keylet::ownerDir(s.sponsee.id())));

    SponsorshipEntryW sp(s.sponsor.id(), s.sponsee.id(), av);
    EXPECT_EQ(sp.removeFromLedger(), tesSUCCESS);

    EXPECT_FALSE(sp.exists());
    EXPECT_FALSE(av.exists(key));
    // The sponsor owns the Sponsorship, so the sponsor's reserve is released.
    EXPECT_EQ(ownerCountOf(av, s.sponsor.id()), sponsorOwner - 1);
    EXPECT_EQ(ownerCountOf(av, s.sponsee.id()), sponseeOwner);
    // The unused prefunded fee goes back to the sponsor.
    EXPECT_EQ(balanceOf(av, s.sponsor.id()), sponsorBalance + XRP(25));
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(s.sponsor.id())));
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(s.sponsee.id())));
    EXPECT_TRUE(ledger.exists(key));
}

TEST(SponsorshipEntryTests, remove_from_ledger_bad_directory)
{
    SponsorshipEnv s;
    s.create(4, XRP(25));
    auto const& ledger = s.env.getClosedLedger();
    auto const key = s.entry();

    for (auto const field : {&sfOwnerNode, &sfSponseeNode})
    {
        ApplyViewImpl av(&ledger, TapNone);
        {
            auto const sle = av.peek(key);
            sle->at(*field) = sle->at(*field) + 1;
            av.update(sle);
        }
        XRPAmount const sponsorBalance = balanceOf(av, s.sponsor.id());

        SponsorshipEntryW sp(s.sponsor.id(), s.sponsee.id(), av);
        EXPECT_EQ(sp.removeFromLedger(), tefBAD_LEDGER);
        EXPECT_TRUE(sp.exists());
        EXPECT_TRUE(av.exists(key));
        EXPECT_EQ(ownerCountOf(av, s.sponsor.id()), 1u);
        EXPECT_EQ(balanceOf(av, s.sponsor.id()), sponsorBalance);
    }
}

TEST(SponsorshipEntryTests, missing_writable_entry)
{
    EntryTestEnv e;
    SponsorshipEntryW missing(e.alice.id(), e.bob.id(), e.apply());
    ASSERT_FALSE(missing.exists());
    EXPECT_THROW(std::ignore = missing.decrementPrefundedReserveCount(1), std::logic_error);
}

}  // namespace xrpl::test
