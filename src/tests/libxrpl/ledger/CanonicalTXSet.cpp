#include <xrpl/ledger/CanonicalTXSet.h>

#include <tests/libxrpl/helpers/Account.h>
#include <tests/libxrpl/helpers/TxTest.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/safe_cast.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol_autogen/transactions/AccountSet.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

std::shared_ptr<STTx const>
makeSeqTx(AccountID const& account, std::uint32_t seq)
{
    return std::make_shared<STTx>(ttACCOUNT_SET, [&](STObject& tx) {
        tx.setAccountID(sfAccount, account);
        tx.setFieldU32(sfSequence, seq);
        tx.setFieldAmount(sfFee, XRPAmount{10});
    });
}

std::shared_ptr<STTx const>
makeTicketTx(AccountID const& account, std::uint32_t ticketSeq)
{
    return std::make_shared<STTx>(ttACCOUNT_SET, [&](STObject& tx) {
        tx.setAccountID(sfAccount, account);
        tx.setFieldU32(sfSequence, 0);
        tx.setFieldU32(sfTicketSequence, ticketSeq);
        tx.setFieldAmount(sfFee, XRPAmount{10});
    });
}

AccountID
makeAccountFromSeed(std::uint32_t index)
{
    auto const digest = sha512Half(index);
    AccountID id;
    std::memcpy(id.begin(), digest.begin(), id.size());
    return id;
}

UInt256
expectedXorKey(AccountID const& account, UInt256 const& salt)
{
    UInt256 ret = beast::kZero;
    std::memcpy(ret.begin(), account.begin(), account.size());
    ret ^= salt;
    return ret;
}

}  // namespace

TEST(CanonicalTXSet, hash_prefix_value)
{
    static_assert(safeCast<std::uint32_t>(HashPrefix::CanonicalAccount) == 0x43414E00);
    SUCCEED();
}

TEST(CanonicalTXSet, account_key_derivation_xor_and_hash_modes)
{
    auto const salt = sha512Half(std::uint32_t{42});
    auto const account = makeAccountFromSeed(1);
    auto const tx = makeSeqTx(account, 1);

    CanonicalTXSet xorSet{salt};
    xorSet.insert(tx);
    ASSERT_EQ(xorSet.size(), 1u);
    EXPECT_EQ(xorSet.begin()->first.getAccount(), expectedXorKey(account, salt));

    CanonicalTXSet hashSet{salt, CanonicalTXSet::AccountKeyMode::Hash};
    hashSet.insert(tx);
    ASSERT_EQ(hashSet.size(), 1u);
    EXPECT_EQ(
        hashSet.begin()->first.getAccount(),
        sha512Half(HashPrefix::CanonicalAccount, salt, account));
    EXPECT_NE(hashSet.begin()->first.getAccount(), expectedXorKey(account, salt));
}

TEST(CanonicalTXSet, hash_mode_eliminates_prefix_adjacency)
{
    // Two accounts that share 159 of 160 bits (differing only in the lowest bit).
    AccountID const target = makeAccountFromSeed(100);
    AccountID sibling = target;
    sibling.data()[AccountID::size() - 1] ^= 0x01;
    ASSERT_NE(target, sibling);

    constexpr std::size_t kBystanders = 30;
    std::vector<std::shared_ptr<STTx const>> txs;
    txs.reserve(kBystanders + 2);
    txs.push_back(makeSeqTx(target, 1));
    txs.push_back(makeSeqTx(sibling, 1));
    for (std::uint32_t i = 0; i < kBystanders; ++i)
        txs.push_back(makeSeqTx(makeAccountFromSeed(200 + i), 1));

    constexpr std::uint32_t kTrials = 500;
    std::size_t xorAdjacent = 0;
    std::size_t hashAdjacent = 0;
    std::size_t hashTargetBeforeSibling = 0;

    auto positionOf = [](CanonicalTXSet const& set, AccountID const& acct) -> std::size_t {
        std::size_t idx = 0;
        for (auto const& [key, tx] : set)
        {
            if (tx->getAccountID(sfAccount) == acct)
                return idx;
            ++idx;
        }
        return set.size();
    };

    for (std::uint32_t trial = 0; trial < kTrials; ++trial)
    {
        auto const salt = sha512Half(std::uint32_t{0x10000 + trial});

        CanonicalTXSet xorSet{salt, CanonicalTXSet::AccountKeyMode::Xor};
        CanonicalTXSet hashSet{salt, CanonicalTXSet::AccountKeyMode::Hash};
        for (auto const& tx : txs)
        {
            xorSet.insert(tx);
            hashSet.insert(tx);
        }

        auto const xorPosTarget = positionOf(xorSet, target);
        auto const xorPosSibling = positionOf(xorSet, sibling);
        if (xorPosTarget + 1 == xorPosSibling || xorPosSibling + 1 == xorPosTarget)
            ++xorAdjacent;

        auto const hashPosTarget = positionOf(hashSet, target);
        auto const hashPosSibling = positionOf(hashSet, sibling);
        if (hashPosTarget + 1 == hashPosSibling || hashPosSibling + 1 == hashPosTarget)
            ++hashAdjacent;
        if (hashPosTarget < hashPosSibling)
            ++hashTargetBeforeSibling;
    }

    // With bitwise XOR, sharing 159 prefix bits pins the pair adjacent on every salt.
    EXPECT_EQ(xorAdjacent, kTrials);

    // With SHA-512Half, uniform random adjacency among 32 accounts is 2/32 = 6.25% (~31/500).
    EXPECT_LT(hashAdjacent, kTrials / 5);
    EXPECT_GT(hashTargetBeforeSibling, kTrials / 4);
    EXPECT_LT(hashTargetBeforeSibling, (3 * kTrials) / 4);
}

TEST(CanonicalTXSet, hash_mode_preserves_account_contiguity_and_operations)
{
    auto const salt = sha512Half(std::uint32_t{99});
    AccountID const alice = makeAccountFromSeed(10);
    AccountID const bob = makeAccountFromSeed(11);
    AccountID const carol = makeAccountFromSeed(12);

    CanonicalTXSet set{salt, CanonicalTXSet::AccountKeyMode::Hash};
    set.insert(makeSeqTx(bob, 1));
    set.insert(makeTicketTx(alice, 5));
    set.insert(makeSeqTx(alice, 12));
    set.insert(makeSeqTx(carol, 1));
    set.insert(makeSeqTx(alice, 10));
    set.insert(makeTicketTx(alice, 3));
    set.insert(makeSeqTx(alice, 11));

    EXPECT_EQ(set.accountTxCount(alice), 5u);
    EXPECT_EQ(set.accountTxCount(bob), 1u);
    EXPECT_EQ(set.accountTxCount(carol), 1u);

    // All transactions for Alice must appear contiguously: Sequences 10, 11, 12, then Tickets 3, 5.
    std::vector<std::uint32_t> aliceOrder;
    bool seenAlice = false;
    bool leftAlice = false;
    for (auto const& [key, tx] : set)
    {
        if (tx->getAccountID(sfAccount) == alice)
        {
            EXPECT_FALSE(leftAlice);
            seenAlice = true;
            auto const seq = tx->getSeqProxy();
            aliceOrder.push_back(seq.isSeq() ? seq.value() : 1000u + seq.value());
        }
        else if (seenAlice)
        {
            leftAlice = true;
        }
    }
    EXPECT_EQ(aliceOrder, (std::vector<std::uint32_t>{10, 11, 12, 1003, 1005}));

    // popAcctTransaction is called after the current tx has been applied/erased
    // and returns the next consecutive sequence, then the lowest ticket.
    auto const first = makeSeqTx(alice, 10);
    EXPECT_EQ(
        set.eraseAccountTxsIf(
            alice,
            [](STTx const& tx) {
                return tx.getSeqProxy().isSeq() && tx.getSeqProxy().value() == 10u;
            }),
        1u);
    auto const next11 = set.popAcctTransaction(first);
    ASSERT_NE(next11, nullptr);
    EXPECT_EQ(next11->getSeqProxy().value(), 11u);
    auto const next12 = set.popAcctTransaction(next11);
    ASSERT_NE(next12, nullptr);
    EXPECT_EQ(next12->getSeqProxy().value(), 12u);
    auto const nextTicket = set.popAcctTransaction(next12);
    ASSERT_NE(nextTicket, nullptr);
    EXPECT_TRUE(nextTicket->getSeqProxy().isTicket());
    EXPECT_EQ(nextTicket->getSeqProxy().value(), 3u);

    // eraseAccountTxsIf removes only matching transactions for that account.
    auto const erased =
        set.eraseAccountTxsIf(alice, [](STTx const& tx) { return tx.getSeqProxy().isTicket(); });
    EXPECT_EQ(erased, 1u);
    EXPECT_EQ(set.accountTxCount(alice), 0u);
    EXPECT_EQ(set.accountTxCount(bob), 1u);

    // reset preserves Hash mode under the new salt.
    auto const newSalt = sha512Half(std::uint32_t{100});
    set.reset(newSalt);
    EXPECT_TRUE(set.empty());
    set.insert(makeSeqTx(alice, 1));
    EXPECT_EQ(
        set.begin()->first.getAccount(), sha512Half(HashPrefix::CanonicalAccount, newSalt, alice));
}

TEST(CanonicalTXSet, amendment_gating_in_ledger_close)
{
    auto runWithFeatures = [](FeatureBitset const& features) {
        TxTest env{features};
        std::array<Account, 8> const accounts{
            Account{"alice"},
            Account{"bob"},
            Account{"carol"},
            Account{"dave"},
            Account{"erin"},
            Account{"frank"},
            Account{"grace"},
            Account{"heidi"}};
        for (auto const& acct : accounts)
            env.createAccount(acct, XRP(1000));

        auto const salt = env.getClosedLedger().header().hash;
        for (auto const& acct : accounts)
        {
            auto const res = env.submit(transactions::AccountSetBuilder(acct.id()), acct);
            EXPECT_TRUE(res.applied);
        }
        env.close();

        std::vector<std::pair<std::uint32_t, AccountID>> indexed;
        for (auto const& [tx, meta] : env.getClosedLedger().txs)
        {
            if (tx->getTxnType() == ttACCOUNT_SET)
                indexed.emplace_back(
                    meta->getFieldU32(sfTransactionIndex), tx->getAccountID(sfAccount));
        }
        std::ranges::sort(indexed, {}, &std::pair<std::uint32_t, AccountID>::first);
        std::vector<AccountID> appliedOrder;
        appliedOrder.reserve(indexed.size());
        for (auto const& [idx, acct] : indexed)
            appliedOrder.push_back(acct);

        auto const keyMode = features[fixCanonicalAccountSort]
            ? CanonicalTXSet::AccountKeyMode::Hash
            : CanonicalTXSet::AccountKeyMode::Xor;
        CanonicalTXSet expected{salt, keyMode};
        for (auto const& acct : accounts)
            expected.insert(makeSeqTx(acct.id(), 1));

        std::vector<AccountID> expectedOrder;
        for (auto const& [key, tx] : expected)
            expectedOrder.push_back(tx->getAccountID(sfAccount));

        EXPECT_EQ(appliedOrder, expectedOrder);
        return appliedOrder;
    };

    auto const withFix = allFeatures();
    ASSERT_TRUE(withFix[fixCanonicalAccountSort]);
    auto const withoutFix = withFix - fixCanonicalAccountSort;
    ASSERT_FALSE(withoutFix[fixCanonicalAccountSort]);

    auto const xorOrder = runWithFeatures(withoutFix);
    auto const hashOrder = runWithFeatures(withFix);
    EXPECT_EQ(xorOrder.size(), 8u);
    EXPECT_EQ(hashOrder.size(), 8u);
    EXPECT_NE(xorOrder, hashOrder);
}

}  // namespace xrpl::test
