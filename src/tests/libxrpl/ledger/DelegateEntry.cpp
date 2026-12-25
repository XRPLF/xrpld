#include <xrpl/ledger/entries/DelegateEntry.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>
#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/Permissions.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol_autogen/transactions/DelegateSet.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>

namespace xrpl::test {

namespace {

std::uint32_t
ownerCountOf(ReadView const& view, AccountID const& id)
{
    return view.read(keylet::account(id))->at(sfOwnerCount);
}

STArray
permissions(std::initializer_list<std::uint32_t> values)
{
    STArray arr;
    for (auto const v : values)
    {
        STObject p = STObject::makeInnerObject(sfPermission);
        p.setFieldU32(sfPermissionValue, v);
        arr.pushBack(std::move(p));
    }
    return arr;
}

STTx
txOfType(TxType type, AccountID const& account)
{
    return STTx(type, [&](STObject& obj) { obj.setAccountID(sfAccount, account); });
}

struct DelegateEnv
{
    TxTest env;
    Account const alice{"alice"};  // delegator
    Account const bob{"bob"};      // delegate
    Account const carol{"carol"};

    DelegateEnv()
    {
        env.createAccount(alice, XRP(10'000));
        env.createAccount(bob, XRP(10'000));
        env.createAccount(carol, XRP(10'000));
    }

    void
    delegate(std::initializer_list<std::uint32_t> perms)
    {
        EXPECT_EQ(
            env.submit(
                   transactions::DelegateSetBuilder{alice.id(), bob.id(), permissions(perms)},
                   alice)
                .ter,
            tesSUCCESS);
        env.close();
    }

    [[nodiscard]] Keylet
    entry() const
    {
        return keylet::delegate(alice.id(), bob.id());
    }
};

}  // namespace

TEST(DelegateEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<DelegateEntry>(
        e,
        keylet::delegate(e.alice.id(), e.bob.id()),
        "delegate(account, authorizedAccount)",
        e.alice.id(),
        e.bob.id());

    // Both arguments are AccountIDs, so the assertion above only has teeth
    // if their order matters.
    EXPECT_NE(
        keylet::delegate(e.alice.id(), e.bob.id()).key,
        keylet::delegate(e.bob.id(), e.alice.id()).key);
}

TEST(DelegateEntryTests, missing_entry)
{
    EntryTestEnv e;
    DelegateEntryR const missing(e.alice.id(), e.bob.id(), e.read());
    ASSERT_FALSE(missing.exists());

    // No delegation means no permission, for any transaction type.
    EXPECT_EQ(
        missing.checkTxPermission(txOfType(ttPAYMENT, e.alice.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
    EXPECT_EQ(
        missing.checkTxPermission(txOfType(ttACCOUNT_SET, e.alice.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
    EXPECT_TRUE(missing.getGranularPermission(ttTRUST_SET).empty());
}

TEST(DelegateEntryTests, check_tx_permission)
{
    DelegateEnv d;
    d.delegate({Permission::txToPermissionType(ttPAYMENT)});
    auto const& ledger = d.env.getClosedLedger();
    ASSERT_TRUE(ledger.exists(d.entry()));

    DelegateEntryR const del(d.alice.id(), d.bob.id(), ledger);
    ASSERT_TRUE(del.exists());

    EXPECT_EQ(del.checkTxPermission(txOfType(ttPAYMENT, d.alice.id())), NotTEC{tesSUCCESS});
    EXPECT_EQ(
        del.checkTxPermission(txOfType(ttACCOUNT_SET, d.alice.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
    EXPECT_EQ(
        del.checkTxPermission(txOfType(ttESCROW_CREATE, d.alice.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
    // The reverse delegation does not exist.
    DelegateEntryR const reverse(d.bob.id(), d.alice.id(), ledger);
    EXPECT_FALSE(reverse.exists());
    EXPECT_EQ(
        reverse.checkTxPermission(txOfType(ttPAYMENT, d.bob.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
}

TEST(DelegateEntryTests, granular_permission)
{
    DelegateEnv d;
    d.delegate(
        {Permission::txToPermissionType(ttPAYMENT),
         TrustlineAuthorize,
         TrustlineFreeze,
         AccountDomainSet});
    auto const& ledger = d.env.getClosedLedger();

    DelegateEntryR const del(d.alice.id(), d.bob.id(), ledger);
    ASSERT_TRUE(del.exists());

    auto const trustSet = del.getGranularPermission(ttTRUST_SET);
    EXPECT_EQ(trustSet.size(), 2u);
    EXPECT_TRUE(trustSet.contains(TrustlineAuthorize));
    EXPECT_TRUE(trustSet.contains(TrustlineFreeze));
    EXPECT_FALSE(trustSet.contains(TrustlineUnfreeze));

    auto const accountSet = del.getGranularPermission(ttACCOUNT_SET);
    EXPECT_EQ(accountSet.size(), 1u);
    EXPECT_TRUE(accountSet.contains(AccountDomainSet));

    // A transaction-level permission is not a granular permission.
    EXPECT_TRUE(del.getGranularPermission(ttPAYMENT).empty());
    EXPECT_TRUE(del.getGranularPermission(ttOFFER_CREATE).empty());

    // The transaction-level Payment permission still allows Payment.
    EXPECT_EQ(del.checkTxPermission(txOfType(ttPAYMENT, d.alice.id())), NotTEC{tesSUCCESS});
    // Granular permissions do not grant the whole transaction type through
    // checkTxPermission, which only matches transaction-level values.
    EXPECT_EQ(
        del.checkTxPermission(txOfType(ttTRUST_SET, d.alice.id())),
        NotTEC{terNO_DELEGATE_PERMISSION});
}

TEST(DelegateEntryTests, remove_from_ledger)
{
    DelegateEnv d;
    d.delegate({Permission::txToPermissionType(ttPAYMENT)});
    auto const& ledger = d.env.getClosedLedger();
    auto const key = d.entry();
    ASSERT_TRUE(ledger.read(key)->isFieldPresent(sfDestinationNode));

    ApplyViewImpl av(&ledger, TapNone);
    ASSERT_EQ(ownerCountOf(av, d.alice.id()), 1u);
    std::uint32_t const bobOwner = ownerCountOf(av, d.bob.id());

    DelegateEntryW del(d.alice.id(), d.bob.id(), av);
    EXPECT_EQ(del.removeFromLedger(), tesSUCCESS);

    EXPECT_FALSE(del.exists());
    EXPECT_FALSE(av.exists(key));
    // Only the delegator pays the reserve for the Delegate object.
    EXPECT_EQ(ownerCountOf(av, d.alice.id()), 0u);
    EXPECT_EQ(ownerCountOf(av, d.bob.id()), bobOwner);
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(d.alice.id())));
    EXPECT_TRUE(dirIsEmpty(av, keylet::ownerDir(d.bob.id())));
    EXPECT_TRUE(ledger.exists(key));
}

TEST(DelegateEntryTests, remove_from_ledger_bad_directory)
{
    DelegateEnv d;
    d.delegate({Permission::txToPermissionType(ttPAYMENT)});
    auto const& ledger = d.env.getClosedLedger();
    auto const key = d.entry();

    {
        ApplyViewImpl av(&ledger, TapNone);
        auto const sle = av.peek(key);
        sle->at(sfOwnerNode) = sle->at(sfOwnerNode) + 1;
        av.update(sle);

        DelegateEntryW del(d.alice.id(), d.bob.id(), av);
        EXPECT_EQ(del.removeFromLedger(), tefBAD_LEDGER);
        EXPECT_TRUE(del.exists());
        EXPECT_EQ(ownerCountOf(av, d.alice.id()), 1u);
    }
    {
        // The delegator's link is fine, but the delegate's link is broken.
        ApplyViewImpl av(&ledger, TapNone);
        auto const sle = av.peek(key);
        sle->at(sfDestinationNode) = sle->at(sfDestinationNode) + 1;
        av.update(sle);

        DelegateEntryW del(d.alice.id(), d.bob.id(), av);
        EXPECT_EQ(del.removeFromLedger(), tefBAD_LEDGER);
        EXPECT_TRUE(del.exists());
        EXPECT_TRUE(av.exists(key));
        EXPECT_EQ(ownerCountOf(av, d.alice.id()), 1u);
    }
}

}  // namespace xrpl::test
