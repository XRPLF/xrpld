// Tests for per-transactor static access-set extraction.
//
// Two layers:
//   1. AccessSet semantics (conflictsWith / keys) — pure, no ledger.
//   2. accessSetOf(tx, view) content — the declared footprint of each migrated
//      transactor matches expectation, and un-migrated / dynamic ones report
//      touchesGlobal.
//
// The *subset* safety net (declared footprint ⊇ what apply actually touched) is
// enforced continuously: in DEBUG builds Transactor::operator() asserts it on
// every successful apply, so every env.submit() below — and every other test in
// the suite that exercises a migrated transactor — validates it for free.

#include <xrpl/tx/AccessSet.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/AccountSet.h>
#include <xrpl/protocol_autogen/transactions/DIDDelete.h>
#include <xrpl/protocol_autogen/transactions/DelegateSet.h>
#include <xrpl/protocol_autogen/transactions/DepositPreauth.h>
#include <xrpl/protocol_autogen/transactions/OfferCreate.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/protocol_autogen/transactions/SetRegularKey.h>
#include <xrpl/protocol_autogen/transactions/SignerListSet.h>
#include <xrpl/protocol_autogen/transactions/TicketCreate.h>
#include <xrpl/protocol_autogen/transactions/TrustSet.h>
#include <xrpl/tx/applySteps.h>

#include <gtest/gtest.h>
#include <helpers/Account.h>
#include <helpers/IOU.h>
#include <helpers/TxTest.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

// Build a signed STTx from a builder with an explicit sequence (the signature
// is irrelevant to accessSetOf; it never checks it).
template <class Builder>
std::shared_ptr<STTx const>
sttxOf(Builder builder, Account const& signer, std::uint32_t seq)
{
    return builder.setSequence(seq).setFee(XRPAmount{10}).build(signer.pk(), signer.sk()).getSTTx();
}

// Copy `tx` with `edit` applied to its fields (unsigned edits are fine:
// accessSetOf never checks the signature).
std::shared_ptr<STTx const>
edited(std::shared_ptr<STTx const> const& tx, std::function<void(STObject&)> const& edit)
{
    Serializer s;
    tx->add(s);
    STObject obj(SerialIter{s.slice()}, sfTransaction);
    edit(obj);
    return std::make_shared<STTx const>(std::move(obj));
}

// A ledger one past the closed ledger of `env` holding `sle`, for footprints
// that depend on objects a test cannot create through transactions.
std::shared_ptr<Ledger>
closedPlus(TxTest& env, std::shared_ptr<SLE> const& sle)
{
    auto const& closed = *env.getClosedLedgerPtr();
    auto next =
        std::make_shared<Ledger>(closed, env.getCloseTime() + closed.header().closeTimeResolution);
    next->rawInsert(sle);
    return next;
}

std::set<uint256>
keysOf(std::initializer_list<Keylet> ks)
{
    std::set<uint256> out;
    for (auto const& k : ks)
        out.insert(k.key);
    return out;
}

}  // namespace

//------------------------------------------------------------------------------
// 1. AccessSet semantics
//------------------------------------------------------------------------------

TEST(AccessSet, conflict_disjoint)
{
    Account const a("a");
    Account const b("b");

    AccessSet s1;
    s1.accounts.insert(keylet::account(a.id()).key);
    AccessSet s2;
    s2.accounts.insert(keylet::account(b.id()).key);

    EXPECT_FALSE(s1.conflictsWith(s2));
    EXPECT_FALSE(s2.conflictsWith(s1));
}

TEST(AccessSet, conflict_shared_account)
{
    Account const a("a");
    Account const b("b");

    AccessSet s1;
    s1.accounts.insert(keylet::account(a.id()).key);
    s1.accounts.insert(keylet::account(b.id()).key);

    AccessSet s2;  // shares account a
    s2.accounts.insert(keylet::account(a.id()).key);

    EXPECT_TRUE(s1.conflictsWith(s2));
    EXPECT_TRUE(s2.conflictsWith(s1));
}

TEST(AccessSet, conflict_across_categories)
{
    // The same key appearing under different categories still conflicts:
    // conflict is decided on the flat union, not per-category.
    Account const a("a");

    AccessSet s1;
    s1.accounts.insert(keylet::account(a.id()).key);
    AccessSet s2;
    s2.miscObjects.insert(keylet::account(a.id()).key);

    EXPECT_TRUE(s1.conflictsWith(s2));
}

TEST(AccessSet, global_conflicts_with_everything)
{
    Account const a("a");
    AccessSet local;
    local.accounts.insert(keylet::account(a.id()).key);

    AccessSet const g = AccessSet::global();
    EXPECT_TRUE(g.touchesGlobal);
    EXPECT_TRUE(g.conflictsWith(local));
    EXPECT_TRUE(local.conflictsWith(g));
    EXPECT_TRUE(g.conflictsWith(AccessSet{}));  // even with an empty set
}

TEST(AccessSet, keys_is_union_across_categories)
{
    Account const a("a");
    Account const b("b");

    AccessSet s;
    s.accounts.insert(keylet::account(a.id()).key);
    s.trustlines.insert(keylet::account(b.id()).key);  // any key; category is cosmetic
    s.accounts.insert(keylet::account(a.id()).key);    // duplicate

    EXPECT_EQ(s.keys().size(), 2u);
}

//------------------------------------------------------------------------------
// 2. accessSetOf content
//------------------------------------------------------------------------------

TEST(AccessSet, account_set_touches_only_actor)
{
    TxTest env;
    Account const alice("alice");
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::AccountSetBuilder{alice},
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(acc.keys(), keysOf({keylet::account(alice.id())}));
}

TEST(AccessSet, account_set_disable_master_touches_signer_list)
{
    // Disabling the master key checks for a SignerList as an alternative key.
    TxTest env;
    Account const alice("alice");
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::AccountSetBuilder{alice}.setSetFlag(asfDisableMaster),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(acc.keys(), keysOf({keylet::account(alice.id()), keylet::signerList(alice.id())}));
}

TEST(AccessSet, set_regular_key_touches_actor_and_signer_list)
{
    // Removing the regular key of an account with the master key disabled
    // reads its SignerList.
    TxTest env;
    Account const alice("alice");
    Account const reg("reg");
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::SetRegularKeyBuilder{alice}.setRegularKey(reg.id()),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(acc.keys(), keysOf({keylet::account(alice.id()), keylet::signerList(alice.id())}));
}

TEST(AccessSet, signer_list_set_touches_actor_and_signer_list)
{
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.close();

    STArray signerEntries(1);
    signerEntries.push_back(STObject::makeInnerObject(sfSignerEntry));
    signerEntries.back()[sfAccount] = bob.id();
    signerEntries.back()[sfSignerWeight] = std::uint16_t{1};

    auto const stx = sttxOf(
        transactions::SignerListSetBuilder{alice, 1}.setSignerEntries(signerEntries),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(acc.keys(), keysOf({keylet::account(alice.id()), keylet::signerList(alice.id())}));
}

TEST(AccessSet, deposit_preauth_touches_actor_authorized_and_preauth_object)
{
    // Preclaim reads the authorized account, which a Payment in the same
    // ledger may create.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::DepositPreauthBuilder{alice}.setAuthorize(bob.id()),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(bob.id()),
             keylet::depositPreauth(alice.id(), bob.id())}));
}

TEST(AccessSet, trust_set_touches_both_endpoints_and_line)
{
    TxTest env;
    Account const alice("alice");
    Account const gw("gateway");
    IOU const usd("USD", gw);
    env.createAccount(alice, XRP(10000));
    env.createAccount(gw, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::TrustSetBuilder{alice}.setLimitAmount(usd.amount(10)),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(gw.id()),
             keylet::trustLine(alice.id(), gw.id(), usd.issue().currency)}));
}

TEST(AccessSet, payment_xrp_direct_touches_src_dst_and_preauth)
{
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::PaymentBuilder{alice, bob, XRP(1)},
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(bob.id()),
             keylet::depositPreauth(bob.id(), alice.id())}));
}

TEST(AccessSet, ticket_create_declares_sequence_range)
{
    TxTest env;
    Account const alice("alice");
    env.createAccount(alice, XRP(10000));
    env.close();

    std::uint32_t const seq = env.getAccountRoot(alice.id()).getSequence();
    std::uint32_t const count = 3;

    auto const stx = sttxOf(transactions::TicketCreateBuilder{alice, count}, alice, seq);
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    // Inclusive range [seq, seq + count] covers both sequence- and ticket-based
    // apply (the machinery may advance the sequence by one before creating).
    std::set<uint256> expected{keylet::account(alice.id()).key};
    for (std::uint32_t i = 0; i <= count; ++i)
        expected.insert(keylet::ticket(alice.id(), SeqProxy::rawTicket(seq + i)).key);
    EXPECT_EQ(acc.keys(), expected);
}

//------------------------------------------------------------------------------
// 3. Fail-safe: dynamic-footprint transactions report touchesGlobal
//------------------------------------------------------------------------------

TEST(AccessSet, payment_with_send_max_is_global)
{
    // Even an all-XRP payment with SendMax routes through the flow engine.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::PaymentBuilder{alice, bob, XRP(1)}.setSendMax(XRP(2)),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

TEST(AccessSet, iou_payment_is_global)
{
    TxTest env;
    Account const gw("gateway");
    Account const alice("alice");
    IOU const usd("USD", gw);
    env.createAccount(gw, XRP(10000), asfDefaultRipple);
    env.createAccount(alice, XRP(10000), asfDefaultRipple);
    env.close();

    auto const stx = sttxOf(
        transactions::PaymentBuilder{gw, alice, usd.amount(5)},
        gw,
        env.getAccountRoot(gw.id()).getSequence());
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

TEST(AccessSet, transactor_without_access_set_is_global)
{
    // OfferCreate is intentionally not migrated (offer crossing has a
    // state-dependent footprint); it must fall back to the global default.
    TxTest env;
    Account const alice("alice");
    Account const gw("gateway");
    IOU const usd("USD", gw);
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::OfferCreateBuilder{alice, usd.amount(10), XRP(10)},
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

TEST(AccessSet, delegate_set_declares_delegatee)
{
    // The Delegate object is linked into the delegatee's owner directory too.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    STArray permissions(1);
    permissions.push_back(STObject::makeInnerObject(sfPermission));
    permissions.back().setFieldU32(sfPermissionValue, ttPAYMENT + 1);
    auto const stx = sttxOf(
        transactions::DelegateSetBuilder{alice, bob.id(), permissions},
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(bob.id()),
             keylet::delegate(alice.id(), bob.id())}));
}

TEST(AccessSet, sponsored_transaction_is_global)
{
    // A sponsor may pay the fee from a Sponsorship object and take on reserve
    // for objects the transaction creates; neither is declared statically.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    Account const carol("carol");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = edited(
        sttxOf(
            transactions::PaymentBuilder{alice, bob, XRP(1)},
            alice,
            env.getAccountRoot(alice.id()).getSequence()),
        [&](STObject& obj) {
            obj.setAccountID(sfSponsor, carol.id());
            obj.setFieldU32(sfSponsorFlags, spfSponsorFee);
        });
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

TEST(AccessSet, multi_signed_transaction_declares_signers)
{
    // Signature checking reads each signer's AccountRoot (regular key, master
    // key flags), so a concurrent change to a signer must conflict.
    TxTest env;
    Account const alice("alice");
    Account const signer1("signer1");
    Account const signer2("signer2");
    env.createAccount(alice, XRP(10000));
    env.close();

    auto const stx = edited(
        sttxOf(
            transactions::AccountSetBuilder{alice},
            alice,
            env.getAccountRoot(alice.id()).getSequence()),
        [&](STObject& obj) {
            STArray signers(2);
            for (auto const* s : {&signer1, &signer2})
            {
                signers.push_back(STObject::makeInnerObject(sfSigner));
                signers.back().setAccountID(sfAccount, s->id());
                signers.back().setFieldVL(sfSigningPubKey, s->pk().slice());
                signers.back().setFieldVL(sfTxnSignature, Blob{1});
            }
            obj.setFieldVL(sfSigningPubKey, Slice{});
            obj.setFieldArray(sfSigners, signers);
        });
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(signer1.id()),
             keylet::account(signer2.id())}));
}

TEST(AccessSet, malformed_signers_is_global)
{
    // A Signers element that is not a Signer has no Account; the footprint cannot be read, so
    // the transaction is serialized against everything instead of throwing.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = edited(
        sttxOf(
            transactions::PaymentBuilder{alice, bob, XRP(1)},
            alice,
            env.getAccountRoot(alice.id()).getSequence()),
        [&](STObject& obj) {
            STArray signers(1);
            signers.push_back(STObject::makeInnerObject(sfMemo));
            signers.back().setFieldVL(sfMemoData, Blob{1});
            obj.setFieldVL(sfSigningPubKey, Slice{});
            obj.setFieldArray(sfSigners, signers);
        });

    AccessSet acc;
    EXPECT_NO_THROW(acc = xrpl::accessSetOf(*stx, env.getClosedLedger()));
    EXPECT_TRUE(acc.touchesGlobal);
}

TEST(AccessSet, ticket_sequenced_declares_ticket_and_proposal)
{
    // Consuming a Ticket also deletes any TransactionProposal keyed to it.
    TxTest env;
    Account const alice("alice");
    env.createAccount(alice, XRP(10000));
    env.close();

    std::uint32_t const ticketSeq = env.getAccountRoot(alice.id()).getSequence() + 1;
    auto const stx = transactions::AccountSetBuilder{alice}
                         .setSequence(0)
                         .setTicketSequence(ticketSeq)
                         .setFee(XRPAmount{10})
                         .build(alice.pk(), alice.sk())
                         .getSTTx();
    auto const acc = xrpl::accessSetOf(*stx, env.getClosedLedger());

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::ticket(alice.id(), SeqProxy::rawTicket(ticketSeq)),
             keylet::txProposal(alice.id(), ticketSeq)}));
}

TEST(AccessSet, proposal_owner_is_declared)
{
    // Deleting a TransactionProposal releases its Owner's reserve.
    TxTest env;
    Account const alice("alice");
    Account const dave("dave");
    env.createAccount(alice, XRP(10000));
    env.createAccount(dave, XRP(10000));
    env.close();

    std::uint32_t const ticketSeq = env.getAccountRoot(alice.id()).getSequence() + 1;
    auto proposal = std::make_shared<SLE>(keylet::txProposal(alice.id(), ticketSeq));
    proposal->setAccountID(sfOwner, dave.id());
    auto const view = closedPlus(env, proposal);

    auto const stx = transactions::AccountSetBuilder{alice}
                         .setSequence(0)
                         .setTicketSequence(ticketSeq)
                         .setFee(XRPAmount{10})
                         .build(alice.pk(), alice.sk())
                         .getSTTx();
    auto const acc = xrpl::accessSetOf(*stx, *view);

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_TRUE(acc.keys().contains(keylet::account(dave.id()).key));
}

TEST(AccessSet, sponsored_object_sponsor_is_declared)
{
    // Deleting a reserve-sponsored object decrements its sponsor's owner count
    // and reads the Sponsorship between the sponsor and the owner.
    TxTest env;
    Account const alice("alice");
    Account const carol("carol");
    env.createAccount(alice, XRP(10000));
    env.createAccount(carol, XRP(10000));
    env.close();

    auto did = std::make_shared<SLE>(keylet::did(alice.id()));
    did->setAccountID(sfAccount, alice.id());
    did->setAccountID(sfSponsor, carol.id());
    auto const view = closedPlus(env, did);

    auto const stx = sttxOf(
        transactions::DIDDeleteBuilder{alice}, alice, env.getAccountRoot(alice.id()).getSequence());
    auto const acc = xrpl::accessSetOf(*stx, *view);

    EXPECT_FALSE(acc.touchesGlobal);
    EXPECT_EQ(
        acc.keys(),
        keysOf(
            {keylet::account(alice.id()),
             keylet::account(carol.id()),
             keylet::did(alice.id()),
             keylet::sponsorship(carol.id(), alice.id())}));
}

TEST(AccessSet, payment_with_domain_is_global)
{
    // A domain payment may delete expired credentials of either party.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::PaymentBuilder{alice, bob, XRP(1)}.setDomainID(uint256{1}),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

TEST(AccessSet, payment_with_credentials_is_global)
{
    // Expired credentials are deleted on use, which changes their owners'
    // AccountRoots and directories.
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    env.createAccount(alice, XRP(10000));
    env.createAccount(bob, XRP(10000));
    env.close();

    auto const stx = sttxOf(
        transactions::PaymentBuilder{alice, bob, XRP(1)}.setCredentialIDs(
            std::vector<uint256>{uint256{7}}),
        alice,
        env.getAccountRoot(alice.id()).getSequence());
    EXPECT_TRUE(xrpl::accessSetOf(*stx, env.getClosedLedger()).touchesGlobal);
}

//------------------------------------------------------------------------------
// 4. Subset safety net (explicit). In DEBUG these apply paths assert the
//    declared footprint ⊇ the touched footprint; tesSUCCESS means it held.
//------------------------------------------------------------------------------

TEST(AccessSet, subset_payment_to_new_account)
{
    // Exercises the absence-probe path: the brand-new destination is read
    // (returns nullptr) and then inserted; both must fall within the declared
    // {src, dst, depositPreauth(dst, src)}.
    TxTest env;
    Account const alice("alice");
    Account const carol("carol");  // never created
    env.createAccount(alice, XRP(10000));
    env.close();

    EXPECT_EQ(
        env.submit(transactions::PaymentBuilder{alice, carol, XRP(100)}, alice).ter, tesSUCCESS);
}

TEST(AccessSet, subset_ticket_create_then_use)
{
    TxTest env;
    Account const alice("alice");
    env.createAccount(alice, XRP(10000));
    env.close();

    std::uint32_t const seq = env.getAccountRoot(alice.id()).getSequence();
    EXPECT_EQ(env.submit(transactions::TicketCreateBuilder{alice, 1}, alice).ter, tesSUCCESS);
    env.close();

    // Use the ticket (a ticket-based AccountSet) — exercises common-footprint
    // ticket handling on the consume side.
    std::uint32_t const ticketSeq = seq + 1;
    EXPECT_EQ(
        env.submit(transactions::AccountSetBuilder{alice}.setTicketSequence(ticketSeq), alice).ter,
        tesSUCCESS);
}

TEST(AccessSet, subset_trust_set_and_signer_list)
{
    TxTest env;
    Account const alice("alice");
    Account const bob("bob");
    Account const gw("gateway");
    IOU const usd("USD", gw);
    env.createAccount(alice, XRP(10000), asfDefaultRipple);
    env.createAccount(gw, XRP(10000), asfDefaultRipple);
    env.close();

    EXPECT_EQ(
        env.submit(transactions::TrustSetBuilder{alice}.setLimitAmount(usd.amount(10)), alice).ter,
        tesSUCCESS);
    env.close();

    STArray signerEntries(1);
    signerEntries.push_back(STObject::makeInnerObject(sfSignerEntry));
    signerEntries.back()[sfAccount] = bob.id();
    signerEntries.back()[sfSignerWeight] = std::uint16_t{1};

    EXPECT_EQ(
        env.submit(
               transactions::SignerListSetBuilder{alice, 1}.setSignerEntries(signerEntries), alice)
            .ter,
        tesSUCCESS);
    env.close();

    // Remove the signer list (destroy path).
    EXPECT_EQ(env.submit(transactions::SignerListSetBuilder{alice, 0}, alice).ter, tesSUCCESS);
}

}  // namespace xrpl::test
