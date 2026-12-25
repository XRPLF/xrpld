#include <xrpl/ledger/entries/DIDEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/DIDSet.h>

#include <gtest/gtest.h>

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

Slice
blob(std::string const& s)
{
    return Slice(s.data(), s.size());
}

}  // namespace

TEST(DIDEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<DIDEntry>(e, keylet::did(e.alice.id()), "did(account)", e.alice.id());
}

TEST(DIDEntryTests, add_to_ledger)
{
    EntryTestEnv e;
    auto& av = e.apply();
    auto const key = keylet::did(e.alice.id());
    ASSERT_FALSE(av.exists(key));
    ASSERT_EQ(ownerCountOf(av, e.alice.id()), 0u);
    ASSERT_TRUE(dirIsEmpty(av, keylet::ownerDir(e.alice.id())));

    DIDEntryW did(e.alice.id(), av);
    did.newSle();
    did->setAccountID(sfAccount, e.alice.id());
    did->setFieldVL(sfDIDDocument, blob("doc"));
    EXPECT_EQ(did.addToLedger(), tesSUCCESS);

    EXPECT_TRUE(did.exists());
    EXPECT_TRUE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, e.alice.id()), 1u);
    EXPECT_FALSE(dirIsEmpty(av, keylet::ownerDir(e.alice.id())));
    EXPECT_TRUE(did->isFieldPresent(sfOwnerNode));

    // Removing it reverses the owner count and the directory link.
    EXPECT_EQ(did.removeFromLedger(), tesSUCCESS);
    EXPECT_FALSE(did.exists());
    EXPECT_FALSE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, e.alice.id()), 0u);
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(e.alice.id())));
}

TEST(DIDEntryTests, add_to_ledger_insufficient_reserve)
{
    EntryTestEnv e;
    auto& av = e.apply();
    auto const key = keylet::did(e.bob.id());

    // Leave bob with less than the reserve for one more object.
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{av.fees().accountReserve(1, 1) - XRPAmount{1}};
        av.update(sle);
    }

    DIDEntryW did(e.bob.id(), av);
    did.newSle();
    did->setAccountID(sfAccount, e.bob.id());
    did->setFieldVL(sfDIDDocument, blob("doc"));
    EXPECT_EQ(did.addToLedger(), tecINSUFFICIENT_RESERVE);

    EXPECT_FALSE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, e.bob.id()), 0u);
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(e.bob.id())));

    // Exactly the reserve is enough.
    {
        auto const sle = av.peek(keylet::account(e.bob.id()));
        sle->at(sfBalance) = STAmount{av.fees().accountReserve(1, 1)};
        av.update(sle);
    }
    EXPECT_EQ(did.addToLedger(), tesSUCCESS);
    EXPECT_TRUE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, e.bob.id()), 1u);
}

TEST(DIDEntryTests, remove_from_ledger)
{
    TxTest env;
    Account const alice{"alice"};
    env.createAccount(alice, XRP(10'000));
    EXPECT_EQ(
        env.submit(transactions::DIDSetBuilder{alice.id()}.setDIDDocument(blob("doc")), alice).ter,
        tesSUCCESS);
    env.close();

    auto const& ledger = env.getClosedLedger();
    auto const key = keylet::did(alice.id());
    ASSERT_TRUE(ledger.exists(key));
    ASSERT_EQ(ownerCountOf(ledger, alice.id()), 1u);

    ApplyViewImpl av(&ledger, TapNone);
    DIDEntryW did(alice.id(), av);
    ASSERT_TRUE(did.exists());
    EXPECT_EQ(did.removeFromLedger(), tesSUCCESS);

    EXPECT_FALSE(did.exists());
    EXPECT_FALSE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, alice.id()), 0u);
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(alice.id())));

    // The closed ledger still has the DID.
    EXPECT_TRUE(ledger.exists(key));
    EXPECT_EQ(ownerCountOf(ledger, alice.id()), 1u);
}

TEST(DIDEntryTests, remove_from_ledger_bad_directory)
{
    TxTest env;
    Account const alice{"alice"};
    env.createAccount(alice, XRP(10'000));
    EXPECT_EQ(
        env.submit(transactions::DIDSetBuilder{alice.id()}.setDIDDocument(blob("doc")), alice).ter,
        tesSUCCESS);
    env.close();

    auto const& ledger = env.getClosedLedger();
    auto const key = keylet::did(alice.id());
    ApplyViewImpl av(&ledger, TapNone);
    {
        auto const sle = av.peek(key);
        sle->at(sfOwnerNode) = sle->at(sfOwnerNode) + 1;
        av.update(sle);
    }

    DIDEntryW did(alice.id(), av);
    EXPECT_EQ(did.removeFromLedger(), tefBAD_LEDGER);
    EXPECT_TRUE(did.exists());
    EXPECT_TRUE(av.exists(key));
    EXPECT_EQ(ownerCountOf(av, alice.id()), 1u);
}

TEST(DIDEntryTests, missing_entry_throws)
{
    EntryTestEnv e;
    DIDEntryW did(e.carol.id(), e.apply());
    ASSERT_FALSE(did.exists());
    EXPECT_THROW(std::ignore = did.removeFromLedger(), std::logic_error);
    EXPECT_THROW(std::ignore = did.addToLedger(), std::logic_error);
}

}  // namespace xrpl::test
