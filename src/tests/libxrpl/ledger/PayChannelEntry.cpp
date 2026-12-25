#include <xrpl/ledger/entries/PayChannelEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/PaymentChannelCreate.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace xrpl::test {

namespace {

struct ChannelEnv
{
    TxTest env;
    Account const alice{"alice"};
    Account const bob{"bob"};
    SeqProxy seq = SeqProxy::rawSequence(0);

    ChannelEnv()
    {
        env.createAccount(alice, XRP(10'000));
        env.createAccount(bob, XRP(10'000));
    }

    // alice opens a channel to bob for 1000 XRP. cancelAfter, if given, is
    // seconds after the current close time.
    void
    create(std::optional<std::uint32_t> cancelAfter = std::nullopt)
    {
        seq = SeqProxy::rawSequence(env.getAccountRoot(alice.id()).getSequence());
        auto pk = alice.pk().slice();
        transactions::PaymentChannelCreateBuilder tx{alice.id(), bob.id(), XRP(1'000), 60, pk};
        if (cancelAfter)
        {
            auto const now = env.getClosedLedger().header().parentCloseTime;
            tx.setCancelAfter(
                static_cast<std::uint32_t>(now.time_since_epoch().count()) + *cancelAfter);
        }
        EXPECT_EQ(env.submit(tx, alice).ter, tesSUCCESS);
        env.close();
    }

    [[nodiscard]] Keylet
    channel() const
    {
        return keylet::payChannel(alice.id(), bob.id(), seq);
    }
};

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

}  // namespace

TEST(PayChannelEntryTests, constructors)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(4);

    expectKeylet<PayChannelEntry>(
        e,
        keylet::payChannel(e.alice.id(), e.bob.id(), seq),
        "payChannel(src, dst, seq)",
        e.alice.id(),
        e.bob.id(),
        seq);

    // Source and destination are both AccountIDs, so the assertion above
    // only has teeth if their order matters.
    EXPECT_NE(
        keylet::payChannel(e.alice.id(), e.bob.id(), seq).key,
        keylet::payChannel(e.bob.id(), e.alice.id(), seq).key);
}

TEST(PayChannelEntryTests, missing_entry_throws)
{
    EntryTestEnv e;
    SeqProxy const seq = SeqProxy::rawSequence(4);

    PayChannelEntryR const r(e.alice.id(), e.bob.id(), seq, e.read());
    ASSERT_FALSE(r.exists());
    EXPECT_THROW(std::ignore = r.isExpired(), std::logic_error);

    PayChannelEntryW w(e.alice.id(), e.bob.id(), seq, e.apply());
    ASSERT_FALSE(w.exists());
    EXPECT_THROW(std::ignore = w.removeFromLedger(), std::logic_error);
}

TEST(PayChannelEntryTests, is_expired)
{
    ChannelEnv c;
    c.create(1'000);
    auto const& ledger = c.env.getClosedLedger();
    ASSERT_TRUE(ledger.rules().enabled(fixCleanup3_2_0));

    PayChannelEntryR const chan(c.alice.id(), c.bob.id(), c.seq, ledger);
    ASSERT_TRUE(chan.exists());
    auto const cancelAfter = chan->at(~sfCancelAfter);
    ASSERT_TRUE(cancelAfter.has_value());
    EXPECT_FALSE(chan->at(~sfExpiration).has_value());
    EXPECT_FALSE(chan.isExpired());

    // Move the channel's CancelAfter relative to the parent close time.
    auto const parentClose =
        static_cast<std::uint32_t>(ledger.header().parentCloseTime.time_since_epoch().count());
    ApplyViewImpl av(&ledger, TapNone);
    auto setCancelAfter = [&](std::optional<std::uint32_t> t) {
        auto const sle = av.peek(c.channel());
        ASSERT_TRUE(sle);
        if (t)
            sle->at(sfCancelAfter) = *t;
        else
            sle->makeFieldAbsent(sfCancelAfter);
        av.update(sle);
    };

    PayChannelEntryR const inView(c.alice.id(), c.bob.id(), c.seq, av);

    // With fixCleanup3_2_0 the comparison is strict: a time equal to the
    // parent close time is not yet past.
    setCancelAfter(parentClose);
    EXPECT_FALSE(inView.isExpired());
    setCancelAfter(parentClose - 1);
    EXPECT_TRUE(inView.isExpired());
    setCancelAfter(parentClose + 1);
    EXPECT_FALSE(inView.isExpired());

    // No time fields at all: never expired.
    setCancelAfter(std::nullopt);
    EXPECT_FALSE(inView.isExpired());

    // Expiration alone also expires the channel.
    {
        auto const sle = av.peek(c.channel());
        sle->at(sfExpiration) = parentClose - 1;
        av.update(sle);
    }
    EXPECT_TRUE(inView.isExpired());
    {
        auto const sle = av.peek(c.channel());
        sle->at(sfExpiration) = parentClose;
        av.update(sle);
    }
    EXPECT_FALSE(inView.isExpired());

    // The read-only entry over the closed ledger still sees the original,
    // unexpired channel: the view's changes were never applied.
    EXPECT_FALSE(chan.isExpired());
}

TEST(PayChannelEntryTests, is_expired_without_fix_cleanup)
{
    // Before fixCleanup3_2_0 a time equal to the parent close time counts as
    // expired.
    FeatureBitset features;
    {
        std::vector<UInt256> feats;
        for ([[maybe_unused]] auto const& [name, supported] : allAmendments())
        {
            if (auto const f = getRegisteredFeature(name); f.has_value())
                feats.push_back(*f);
        }
        features = FeatureBitset(feats) - fixCleanup3_2_0;
    }
    TxTest env{features};
    ASSERT_FALSE(env.getClosedLedger().rules().enabled(fixCleanup3_2_0));
    Account const alice{"alice"};
    Account const bob{"bob"};
    env.createAccount(alice, XRP(10'000));
    env.createAccount(bob, XRP(10'000));

    auto const seq = SeqProxy::rawSequence(env.getAccountRoot(alice.id()).getSequence());
    auto pk = alice.pk().slice();
    EXPECT_EQ(
        env.submit(
               transactions::PaymentChannelCreateBuilder{alice.id(), bob.id(), XRP(1'000), 60, pk}
                   .setCancelAfter(1'000'000),
               alice)
            .ter,
        tesSUCCESS);
    env.close();

    auto const key = keylet::payChannel(alice.id(), bob.id(), seq);
    ASSERT_TRUE(env.getClosedLedger().read(key));
    ApplyViewImpl av(&env.getClosedLedger(), TapNone);
    PayChannelEntryR const chan(alice.id(), bob.id(), seq, av);
    // The view compares against its own parent close time, which is later
    // than the close time captured before the channel was created.
    auto const parentClose =
        static_cast<std::uint32_t>(av.header().parentCloseTime.time_since_epoch().count());

    {
        auto const sle = av.peek(key);
        sle->at(sfCancelAfter) = parentClose;
        av.update(sle);
    }
    EXPECT_TRUE(chan.isExpired());
    {
        auto const sle = av.peek(key);
        sle->at(sfCancelAfter) = parentClose + 1;
        av.update(sle);
    }
    EXPECT_FALSE(chan.isExpired());
}

TEST(PayChannelEntryTests, remove_from_ledger)
{
    ChannelEnv c;
    c.create();
    auto const& ledger = c.env.getClosedLedger();
    auto const key = c.channel();
    ASSERT_TRUE(ledger.read(key));

    ApplyViewImpl av(&ledger, TapNone);
    // Spend 400 XRP of the channel, so 600 XRP should come back.
    {
        auto const sle = av.peek(key);
        sle->at(sfBalance) = STAmount{XRP(400)};
        av.update(sle);
    }
    ASSERT_TRUE(av.read(key)->isFieldPresent(sfDestinationNode));

    std::uint32_t const aliceOwner = ownerCountOf(av, c.alice.id());
    std::uint32_t const bobOwner = ownerCountOf(av, c.bob.id());
    XRPAmount const aliceBalance = balanceOf(av, c.alice.id());
    XRPAmount const bobBalance = balanceOf(av, c.bob.id());
    ASSERT_EQ(aliceOwner, 1u);
    ASSERT_FALSE(dirIsEmpty(av, keylet::ownerDir(c.alice.id())));
    ASSERT_FALSE(dirIsEmpty(av, keylet::ownerDir(c.bob.id())));

    PayChannelEntryW chan(c.alice.id(), c.bob.id(), c.seq, av);
    EXPECT_EQ(chan.removeFromLedger(), tesSUCCESS);

    EXPECT_FALSE(chan.exists());
    EXPECT_FALSE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, c.alice.id()), aliceOwner - 1);
    // The destination's owner count is not charged for the channel.
    EXPECT_EQ(ownerCountOf(av, c.bob.id()), bobOwner);
    EXPECT_EQ(balanceOf(av, c.alice.id()), aliceBalance + XRP(600));
    EXPECT_EQ(balanceOf(av, c.bob.id()), bobBalance);
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(c.alice.id())));
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(c.bob.id())));

    // The entry is empty now, so touching it again throws.
    EXPECT_THROW(std::ignore = chan.removeFromLedger(), std::logic_error);

    // The closed ledger is untouched.
    EXPECT_TRUE(ledger.exists(key));
}

TEST(PayChannelEntryTests, remove_from_ledger_bad_directory)
{
    ChannelEnv c;
    c.create();
    auto const& ledger = c.env.getClosedLedger();
    auto const key = c.channel();

    ApplyViewImpl av(&ledger, TapNone);
    // Point the channel at a directory page it is not on.
    {
        auto const sle = av.peek(key);
        sle->at(sfOwnerNode) = sle->at(sfOwnerNode) + 1;
        av.update(sle);
    }
    std::uint32_t const aliceOwner = ownerCountOf(av, c.alice.id());
    XRPAmount const aliceBalance = balanceOf(av, c.alice.id());

    PayChannelEntryW chan(c.alice.id(), c.bob.id(), c.seq, av);
    EXPECT_EQ(chan.removeFromLedger(), tefBAD_LEDGER);

    // Nothing else changed.
    EXPECT_TRUE(chan.exists());
    EXPECT_TRUE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, c.alice.id()), aliceOwner);
    EXPECT_EQ(balanceOf(av, c.alice.id()), aliceBalance);
}

}  // namespace xrpl::test
