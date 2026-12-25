#include <xrpl/ledger/entries/OfferEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/IOU.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/Sandbox.h>
#include <xrpl/ledger/entries/AccountRootEntry.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/protocol_autogen/transactions/TrustSet.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>

namespace xrpl::test {

namespace {

std::uint32_t
ownerCountOf(ReadView const& view, AccountID const& id)
{
    return view.read(keylet::account(id))->at(sfOwnerCount);
}

struct OfferEnv
{
    TxTest env;
    Account const gw{"gw"};
    Account const alice{"alice"};
    SeqProxy seq = SeqProxy::rawSequence(0);

    OfferEnv()
    {
        env.createAccount(gw, XRP(10'000));
        env.createAccount(alice, XRP(10'000));
        IOU const usd("USD", gw);
        EXPECT_EQ(
            env.submit(
                   transactions::TrustSetBuilder{alice.id()}.setLimitAmount(usd.amount(1'000)),
                   alice)
                .ter,
            tesSUCCESS);
        env.close();
        EXPECT_EQ(
            env.submit(transactions::PaymentBuilder{gw.id(), alice.id(), usd.amount(100)}, gw).ter,
            tesSUCCESS);
        env.close();

        // alice offers 10 USD for 100 XRP. TxTest has no order book DB, so
        // OfferCreate cannot be applied here. Place the offer the way
        // OfferCreate does: owner directory, book directory, offer entry and
        // owner count.
        seq = SeqProxy::rawSequence(env.getAccountRoot(alice.id()).getSequence());
        Sandbox sb(&env.getOpenLedger(), TapNone);
        Keylet const offerIndex = keylet::offer(alice.id(), seq);
        STAmount const takerPays = XRP(100);
        STAmount const takerGets = usd.amount(10);

        auto const ownerNode =
            sb.dirInsert(keylet::ownerDir(alice.id()), offerIndex, describeOwnerDir(alice.id()));
        if (!ownerNode)
        {
            ADD_FAILURE() << "owner directory insert failed";
            return;
        }
        AccountRootEntryW creator(alice.id(), sb);
        creator.increaseOwnerCount(1);

        Book const book{takerPays.asset(), takerGets.asset(), std::nullopt};
        auto const uRate = getRate(takerGets, takerPays);
        Keylet const dir = keylet::quality(keylet::book(book), uRate);
        auto const bookNode = sb.dirAppend(dir, offerIndex, [&](SLE::Ref sle) {
            sle->setFieldH160(sfTakerPaysCurrency, takerPays.asset().get<Issue>().currency);
            sle->setFieldH160(sfTakerPaysIssuer, takerPays.getIssuer());
            sle->setFieldH160(sfTakerGetsCurrency, takerGets.asset().get<Issue>().currency);
            sle->setFieldH160(sfTakerGetsIssuer, takerGets.getIssuer());
            sle->setFieldU64(sfExchangeRate, uRate);
        });
        if (!bookNode)
        {
            ADD_FAILURE() << "book directory append failed";
            return;
        }

        OfferEntryW sleOffer(offerIndex, sb);
        sleOffer.newSle();
        sleOffer->setAccountID(sfAccount, alice.id());
        sleOffer->setFieldU32(sfSequence, seq.value());
        sleOffer->setFieldH256(sfBookDirectory, dir.key);
        sleOffer->setFieldAmount(sfTakerPays, takerPays);
        sleOffer->setFieldAmount(sfTakerGets, takerGets);
        sleOffer->setFieldU64(sfOwnerNode, *ownerNode);
        sleOffer->setFieldU64(sfBookNode, *bookNode);
        sleOffer.insertIntoView();

        // Not closed: TxTest::close() rebuilds the ledger from the applied
        // transactions only, so the offer stays in the open ledger.
        sb.apply(env.getOpenLedger());
    }

    [[nodiscard]] Keylet
    offer() const
    {
        return keylet::offer(alice.id(), seq);
    }
};

}  // namespace

TEST(OfferEntryTests, constructors)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(3);

    expectKeylet<OfferEntry>(
        e, keylet::offer(e.alice.id(), seq), "offer(id, seq)", e.alice.id(), seq);

    expectKeylet<OfferEntry>(e, keylet::offer(e.someID()), "offer(UInt256)", e.someID());
}

TEST(OfferEntryTests, missing_entry)
{
    EntryTestEnv e;
    OfferEntryW offer(keylet::offer(e.alice.id(), SeqProxy::rawSequence(1)), e.apply());
    ASSERT_FALSE(offer.exists());
    // removeFromLedger checks exists() itself, marks the path UNREACHABLE
    // and reports tecINTERNAL. UNREACHABLE aborts a Debug build, so the
    // returned code is only checked where it is compiled out or routed to
    // Antithesis's non-fatal handler.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
    EXPECT_EQ(offer.removeFromLedger(), tecINTERNAL);
    EXPECT_EQ(offer.removeFromLedger(EraseMode::Persistent), tecINTERNAL);
#else
    EXPECT_DEATH(
        (void)offer.removeFromLedger(),
        "xrpl::OfferEntry::removeFromLedger : entry does not exist");
    EXPECT_DEATH(
        (void)offer.removeFromLedger(EraseMode::Persistent),
        "xrpl::OfferEntry::removeFromLedger : entry does not exist");
#endif
}

TEST(OfferEntryTests, remove_from_ledger)
{
    for (auto const mode : {EraseMode::Normal, EraseMode::Persistent})
    {
        OfferEnv o;
        auto const& ledger = o.env.getOpenLedger();
        auto const key = o.offer();
        auto const sle = ledger.read(key);
        ASSERT_TRUE(sle);
        ASSERT_EQ(ownerCountOf(ledger, o.alice.id()), 2u);  // trust line + offer

        Keylet const book{ltDIR_NODE, sle->at(sfBookDirectory)};
        ASSERT_FALSE(dirIsEmpty(ledger, book));
        ASSERT_FALSE(dirIsEmpty(ledger, keylet::ownerDir(o.alice.id())));

        ApplyViewImpl av(&ledger, TapNone);
        OfferEntryW offer(key, av);
        ASSERT_TRUE(offer.exists());
        EXPECT_EQ(offer.removeFromLedger(mode), tesSUCCESS);

        EXPECT_FALSE(offer.exists());
        EXPECT_FALSE(av.exists(key));
        EXPECT_EQ(ownerCountOf(av, o.alice.id()), 1u);
        // The offer left both its book directory and alice's owner directory,
        // and the trust line is still in the owner directory.
        EXPECT_TRUE(dirIsEmpty(av, book));
        EXPECT_FALSE(dirIsEmpty(av, keylet::ownerDir(o.alice.id())));
        EXPECT_TRUE(ledger.exists(key));
        // Only a persistent erase records the offer key as a persistent
        // delete.
        EXPECT_EQ(av.persistentKeys().contains(key.key), mode == EraseMode::Persistent);
    }
}

TEST(OfferEntryTests, remove_from_ledger_bad_directory)
{
    OfferEnv o;
    auto const& ledger = o.env.getOpenLedger();
    auto const key = o.offer();

    {
        ApplyViewImpl av(&ledger, TapNone);
        auto const sle = av.peek(key);
        sle->at(sfOwnerNode) = sle->at(sfOwnerNode) + 1;
        av.update(sle);

        OfferEntryW offer(key, av);
        // A failed directory removal is marked UNREACHABLE, which aborts a
        // Debug build, and returns tefBAD_LEDGER otherwise.
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
        EXPECT_EQ(offer.removeFromLedger(), tefBAD_LEDGER);
        EXPECT_TRUE(offer.exists());
        EXPECT_TRUE(av.exists(key));
        EXPECT_EQ(ownerCountOf(av, o.alice.id()), 2u);
#else
        EXPECT_DEATH(
            (void)offer.removeFromLedger(),
            "xrpl::OfferEntry::removeFromLedger : owner directory removal failed");
#endif
    }
    {
        // Owner directory removal succeeds, then the book directory removal
        // fails.
        ApplyViewImpl av(&ledger, TapNone);
        auto const sle = av.peek(key);
        sle->at(sfBookNode) = sle->at(sfBookNode) + 1;
        av.update(sle);

        OfferEntryW offer(key, av);
#if defined(NDEBUG) || defined(ENABLE_VOIDSTAR)
        EXPECT_EQ(offer.removeFromLedger(), tefBAD_LEDGER);
        EXPECT_TRUE(offer.exists());
        EXPECT_TRUE(av.exists(key));
        EXPECT_EQ(ownerCountOf(av, o.alice.id()), 2u);
#else
        EXPECT_DEATH(
            (void)offer.removeFromLedger(),
            "xrpl::OfferEntry::removeFromLedger : book directory removal failed");
#endif
    }
}

}  // namespace xrpl::test
