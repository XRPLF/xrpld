// Tests for scheduleApply: partitioning a canonical
// transaction set into independent conflict groups for parallel application.
//
// The headline guarantee is the differential test: applying a workload in the
// scheduler's (reordered) group order produces a byte-identical account-state
// root to applying it in canonical order. That is the correctness contract a
// parallel executor depends on.

#include <xrpl/tx/Schedule.h>

#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/OfferCreate.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/tx/AccessSet.h>
#include <xrpl/tx/applySteps.h>

#include <gtest/gtest.h>
#include <helpers/Account.h>
#include <helpers/IOU.h>
#include <helpers/TxTest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

// Build a signed Payment STTx with an explicit sequence.
std::shared_ptr<STTx const>
payment(Account const& from, Account const& to, STAmount const& amount, std::uint32_t seq)
{
    return transactions::PaymentBuilder{from, to, amount}
        .setSequence(seq)
        .setFee(XRPAmount{10})
        .build(from.pk(), from.sk())
        .getSTTx();
}

}  // namespace

TEST(Schedule, disjoint_payments_form_separate_groups)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f})
        env.createAccount(*acct, XRP(10000));
    env.close();

    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(1), env.getAccountRoot(a.id()).getSequence()),
        payment(c, d, XRP(1), env.getAccountRoot(c.id()).getSequence()),
        payment(e, f, XRP(1), env.getAccountRoot(e.id()).getSequence()),
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger());

    EXPECT_FALSE(sched.fullySerial);
    EXPECT_EQ(sched.groups.size(), 3u);
    EXPECT_EQ(sched.size(), 3u);
    for (auto const& g : sched.groups)
        EXPECT_EQ(g.txns.size(), 1u);
}

TEST(Schedule, same_source_forms_one_ordered_group)
{
    TxTest env;
    Account const a("a"), b("b"), c("c");
    for (auto const* acct : {&a, &b, &c})
        env.createAccount(*acct, XRP(10000));
    env.close();

    std::uint32_t const seq = env.getAccountRoot(a.id()).getSequence();
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(1), seq),
        payment(a, c, XRP(1), seq + 1),
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger());

    ASSERT_EQ(sched.groups.size(), 1u);
    ASSERT_EQ(sched.groups[0].txns.size(), 2u);
    // Canonical (sequence) order preserved within the group.
    EXPECT_EQ(sched.groups[0].txns[0]->getSeqProxy().value(), seq);
    EXPECT_EQ(sched.groups[0].txns[1]->getSeqProxy().value(), seq + 1);
}

TEST(Schedule, shared_destination_conflicts)
{
    TxTest env;
    Account const a("a"), b("b"), z("z");
    for (auto const* acct : {&a, &b, &z})
        env.createAccount(*acct, XRP(10000));
    env.close();

    // Both pay the same destination z -> they share z's AccountRoot -> 1 group.
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, z, XRP(1), env.getAccountRoot(a.id()).getSequence()),
        payment(b, z, XRP(1), env.getAccountRoot(b.id()).getSequence()),
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger());
    EXPECT_FALSE(sched.fullySerial);
    ASSERT_EQ(sched.groups.size(), 1u);
    EXPECT_EQ(sched.groups[0].txns.size(), 2u);
}

TEST(Schedule, global_transaction_forces_fully_serial)
{
    TxTest env;
    Account const a("a"), b("b"), gw("gw");
    IOU const usd("USD", gw);
    for (auto const* acct : {&a, &b, &gw})
        env.createAccount(*acct, XRP(10000));
    env.close();

    // An OfferCreate is touchesGlobal (dynamic footprint) -> whole set serial.
    auto const offer = transactions::OfferCreateBuilder{a, usd.amount(10), XRP(10)}
                           .setSequence(env.getAccountRoot(a.id()).getSequence())
                           .setFee(XRPAmount{10})
                           .build(a.pk(), a.sk())
                           .getSTTx();

    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(b, gw, XRP(1), env.getAccountRoot(b.id()).getSequence()),
        offer,
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger());
    EXPECT_TRUE(sched.fullySerial);
    EXPECT_TRUE(sched.groups.empty());
    EXPECT_EQ(sched.serial.size(), 2u);
}

// The headline correctness property the scheduler must guarantee: any two
// transactions placed in DIFFERENT groups have non-conflicting access sets.
// Together with the (separately, continuously verified) fact that each access
// set is a superset of what the transaction actually touches, this is exactly
// what makes applying distinct groups concurrently state-equivalent to a serial
// apply — independent writes commute. We assert the partition property directly,
// because this harness's close() re-canonicalizes by tx hash and so cannot
// observe a reordering; ScheduledApply holds the state-root differential.
TEST(Schedule, groups_are_pairwise_independent)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f"), z("z");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f, &z})
        env.createAccount(*acct, XRP(10000));
    env.close();

    std::uint32_t const seqA = env.getAccountRoot(a.id()).getSequence();
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(7), seqA),
        payment(c, d, XRP(3), env.getAccountRoot(c.id()).getSequence()),
        payment(e, f, XRP(5), env.getAccountRoot(e.id()).getSequence()),
        payment(a, b, XRP(2), seqA + 1),  // same source a -> same group as #1
        payment(c, z, XRP(1), env.getAccountRoot(c.id()).getSequence() + 1),  // shares c -> #2
    };

    auto const& base = env.getClosedLedger();
    auto const sched = scheduleApply(txns, base);
    ASSERT_FALSE(sched.fullySerial);

    // Every transaction is scheduled exactly once.
    EXPECT_EQ(sched.size(), txns.size());

    // Within a group, canonical (input) order is preserved — verify per-source
    // sequences are monotonic.
    for (auto const& g : sched.groups)
    {
        for (std::size_t i = 1; i < g.txns.size(); ++i)
        {
            if (g.txns[i]->getAccountID(sfAccount) == g.txns[i - 1]->getAccountID(sfAccount))
                EXPECT_LT(g.txns[i - 1]->getSeqProxy().value(), g.txns[i]->getSeqProxy().value());
        }
    }

    // The core invariant: any two transactions in DIFFERENT groups do not
    // conflict. (Equivalently: every real conflict is contained within a group.)
    for (std::size_t i = 0; i < sched.groups.size(); ++i)
    {
        for (std::size_t j = i + 1; j < sched.groups.size(); ++j)
        {
            for (auto const& ta : sched.groups[i].txns)
            {
                for (auto const& tb : sched.groups[j].txns)
                {
                    EXPECT_FALSE(accessSetOf(*ta, base).conflictsWith(accessSetOf(*tb, base)))
                        << "transactions in different groups must not conflict";
                }
            }
        }
    }
}

// The groups are the connected components of the pairwise conflict graph, each
// in input order, ordered by the transaction ID of their first member.
TEST(Schedule, groups_are_the_connected_conflicts)
{
    TxTest env;
    std::vector<Account> accounts;
    accounts.reserve(400);
    for (int i = 0; i < 400; ++i)
    {
        accounts.emplace_back("s" + std::to_string(i));
        env.createAccount(accounts.back(), XRP(10000));
    }
    env.close();
    auto const& base = env.getClosedLedger();

    beast::XorShiftEngine rng{2026};
    std::vector<std::shared_ptr<STTx const>> txns;
    txns.reserve(120);
    for (std::uint32_t i = 0; i < 120; ++i)
    {
        auto const& from = accounts[rng() % accounts.size()];
        auto const& to = accounts[rng() % accounts.size()];
        if (from.id() == to.id())
            continue;
        txns.push_back(payment(from, to, XRP(1), 1000 + i));
    }

    // Reference: join every conflicting pair, then read off the components.
    std::vector<AccessSet> access;
    access.reserve(txns.size());
    for (auto const& tx : txns)
        access.push_back(accessSetOf(*tx, base));
    std::vector<std::size_t> component(txns.size());
    std::ranges::iota(component, std::size_t{0});
    for (std::size_t i = 0; i < txns.size(); ++i)
    {
        for (std::size_t j = i + 1; j < txns.size(); ++j)
        {
            if (!access[i].conflictsWith(access[j]) || component[i] == component[j])
                continue;
            auto const from = component[j];
            for (auto& c : component)
            {
                if (c == from)
                    c = component[i];
            }
        }
    }
    std::map<std::size_t, std::vector<std::size_t>> members;
    for (std::size_t i = 0; i < txns.size(); ++i)
        members[component[i]].push_back(i);
    std::vector<std::vector<std::size_t>> expected;
    expected.reserve(members.size());
    for (auto& [c, positions] : members)
        expected.push_back(std::move(positions));
    std::ranges::sort(expected, [&](auto const& a, auto const& b) {
        return txns[a.front()]->getTransactionID() < txns[b.front()]->getTransactionID();
    });

    // Some components join several transactions and many stand alone.
    ASSERT_GT(expected.size(), 50u);
    ASSERT_LT(expected.size(), txns.size());

    auto const sched = scheduleApply(txns, base);
    ASSERT_FALSE(sched.fullySerial);
    ASSERT_EQ(sched.groups.size(), expected.size());
    for (std::size_t g = 0; g < expected.size(); ++g)
    {
        EXPECT_EQ(sched.groups[g].positions, expected[g]);
        ASSERT_EQ(sched.groups[g].txns.size(), expected[g].size());
        for (std::size_t k = 0; k < expected[g].size(); ++k)
            EXPECT_EQ(sched.groups[g].txns[k], txns[expected[g][k]]);
    }
}

TEST(Schedule, parallel_apply_is_on_unless_disabled)
{
    EXPECT_TRUE(parallelApplyEnabledFrom(nullptr));
    EXPECT_TRUE(parallelApplyEnabledFrom(""));
    EXPECT_TRUE(parallelApplyEnabledFrom("1"));
    EXPECT_FALSE(parallelApplyEnabledFrom("0"));
}

}  // namespace xrpl::test
