// Tests for scheduleApply: partitioning a canonical
// transaction set into independent conflict groups for parallel application.
//
// The headline guarantee is the differential test: applying a workload in the
// scheduler's (reordered) group order produces a byte-identical account-state
// root to applying it in canonical order. That is the correctness contract a
// parallel executor depends on.

#include <xrpl/tx/Schedule.h>

#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Indexes.h>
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
#include <limits>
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
    ASSERT_EQ(sched.groups.size(), 1u);
    EXPECT_EQ(sched.groups[0].txns.size(), 2u);
}

// A transaction with no static footprint applies after every transaction
// before it and before every transaction after it: it is a wave of its own,
// and the waves on either side keep their independent groups.
TEST(Schedule, a_global_transaction_is_a_wave_of_its_own)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), gw("gw");
    IOU const usd("USD", gw);
    for (auto const* acct : {&a, &b, &c, &d, &e, &gw})
        env.createAccount(*acct, XRP(10000));
    env.close();
    auto const seq = [&](Account const& acct) {
        return env.getAccountRoot(acct.id()).getSequence();
    };

    // An OfferCreate is touchesGlobal (dynamic footprint).
    auto const offer = transactions::OfferCreateBuilder{a, usd.amount(10), XRP(10)}
                           .setSequence(seq(a))
                           .setFee(XRPAmount{10})
                           .build(a.pk(), a.sk())
                           .getSTTx();

    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(b, gw, XRP(1), seq(b)),
        payment(c, d, XRP(1), seq(c)),
        offer,
        payment(b, e, XRP(1), seq(b) + 1),
    };
    ASSERT_TRUE(accessSetOf(*offer, env.getClosedLedger()).touchesGlobal);

    auto const sched = scheduleApply(txns, env.getClosedLedger());
    EXPECT_EQ(sched.size(), txns.size());
    ASSERT_EQ(sched.waves.size(), 3u);

    std::vector<std::vector<std::vector<std::size_t>>> waves;
    for (auto const& wave : sched.waves)
    {
        auto& groups = waves.emplace_back();
        for (auto g = wave.firstGroup; g < wave.endGroup; ++g)
            groups.push_back(sched.groups[g].positions);
        std::ranges::sort(groups);
    }
    EXPECT_EQ(
        waves, (std::vector<std::vector<std::vector<std::size_t>>>{{{0}, {1}}, {{2}}, {{3}}}));
    EXPECT_EQ(sched.waves[1].firstPosition, 2u);
    EXPECT_EQ(sched.waves[1].endPosition, 3u);
    EXPECT_TRUE(sched.waves[1].keys.empty());
}

// Consecutive global transactions apply in input order in one group of one wave.
TEST(Schedule, consecutive_global_transactions_share_a_group)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), gw("gw");
    IOU const usd("USD", gw);
    for (auto const* acct : {&a, &b, &c, &d, &gw})
        env.createAccount(*acct, XRP(10000));
    env.close();
    auto const offer = [&](Account const& acct) {
        return transactions::OfferCreateBuilder{acct, usd.amount(10), XRP(10)}
            .setSequence(env.getAccountRoot(acct.id()).getSequence())
            .setFee(XRPAmount{10})
            .build(acct.pk(), acct.sk())
            .getSTTx();
    };

    std::vector<std::shared_ptr<STTx const>> const txns{
        offer(a),
        offer(b),
        payment(c, d, XRP(1), env.getAccountRoot(c.id()).getSequence()),
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger());
    EXPECT_EQ(sched.size(), txns.size());
    ASSERT_EQ(sched.waves.size(), 2u);
    ASSERT_EQ(sched.waves[0].endGroup - sched.waves[0].firstGroup, 1u);
    EXPECT_EQ(sched.groups[sched.waves[0].firstGroup].positions, (std::vector<std::size_t>{0, 1}));
    EXPECT_EQ(sched.groups[sched.waves[0].firstGroup].txns[0], txns[0]);
    EXPECT_EQ(sched.groups[sched.waves[0].firstGroup].txns[1], txns[1]);
    ASSERT_EQ(sched.waves[1].endGroup - sched.waves[1].firstGroup, 1u);
    EXPECT_EQ(sched.groups[sched.waves[1].firstGroup].positions, (std::vector<std::size_t>{2}));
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
    ASSERT_EQ(sched.groups.size(), expected.size());
    for (std::size_t g = 0; g < expected.size(); ++g)
    {
        EXPECT_EQ(sched.groups[g].positions, expected[g]);
        ASSERT_EQ(sched.groups[g].txns.size(), expected[g].size());
        for (std::size_t k = 0; k < expected[g].size(); ++k)
            EXPECT_EQ(sched.groups[g].txns[k], txns[expected[g][k]]);
    }
}

namespace {

// Positions of `txns` grouped into the connected components of their pairwise
// access-set conflicts.
std::vector<std::vector<std::size_t>>
conflictComponents(
    std::vector<std::shared_ptr<STTx const>> const& txns,
    std::vector<std::size_t> const& positions,
    ReadView const& base)
{
    std::vector<AccessSet> access;
    access.reserve(positions.size());
    for (auto const pos : positions)
        access.push_back(accessSetOf(*txns[pos], base));
    std::vector<std::size_t> component(positions.size());
    std::ranges::iota(component, std::size_t{0});
    for (std::size_t i = 0; i < positions.size(); ++i)
    {
        for (std::size_t j = i + 1; j < positions.size(); ++j)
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
    for (std::size_t i = 0; i < positions.size(); ++i)
        members[component[i]].push_back(positions[i]);
    std::vector<std::vector<std::size_t>> out;
    out.reserve(members.size());
    for (auto& [c, m] : members)
        out.push_back(std::move(m));
    return out;
}

}  // namespace

// A transaction that would grow a group past the cap closes the wave; the
// next wave starts with it and groups only the transactions after it.
TEST(Schedule, a_group_over_the_cap_starts_a_wave)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f"), g("g");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f, &g})
        env.createAccount(*acct, XRP(10000));
    env.close();
    auto const seq = [&](Account const& acct) {
        return env.getAccountRoot(acct.id()).getSequence();
    };

    // A chain a-b-c-d-g broken by an unrelated e-f.
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(1), seq(a)),
        payment(b, c, XRP(1), seq(b)),
        payment(c, d, XRP(1), seq(c)),
        payment(e, f, XRP(1), seq(e)),
        payment(d, g, XRP(1), seq(d)),
    };

    auto const sched = scheduleApply(txns, env.getClosedLedger(), 2);

    EXPECT_EQ(sched.size(), txns.size());
    ASSERT_EQ(sched.waves.size(), 2u);

    auto const& first = sched.waves[0];
    EXPECT_EQ(first.firstPosition, 0u);
    EXPECT_EQ(first.endPosition, 2u);
    ASSERT_EQ(first.endGroup - first.firstGroup, 1u);
    EXPECT_EQ(sched.groups[first.firstGroup].positions, (std::vector<std::size_t>{0, 1}));
    EXPECT_EQ(first.keys.size(), first.keyIndex.size());
    EXPECT_TRUE(first.keyIndex.contains(keylet::account(a.id()).key));
    EXPECT_FALSE(first.keyIndex.contains(keylet::account(d.id()).key));

    auto const& second = sched.waves[1];
    EXPECT_EQ(second.firstPosition, 2u);
    EXPECT_EQ(second.endPosition, 5u);
    EXPECT_EQ(second.firstGroup, first.endGroup);
    ASSERT_EQ(second.endGroup, sched.groups.size());
    std::vector<std::vector<std::size_t>> secondGroups;
    for (auto i = second.firstGroup; i < second.endGroup; ++i)
        secondGroups.push_back(sched.groups[i].positions);
    std::ranges::sort(secondGroups);
    EXPECT_EQ(secondGroups, (std::vector<std::vector<std::size_t>>{{2, 4}, {3}}));
    EXPECT_FALSE(second.keyIndex.contains(keylet::account(a.id()).key));
    EXPECT_TRUE(second.keyIndex.contains(keylet::account(c.id()).key));
}

// Payments from a few senders to many destinations join into one group once
// there are enough of them; with a cap every wave's groups stay within it,
// each wave is the components of its own transactions, and a wave closes only
// where its next transaction would push a group past the cap.
TEST(Schedule, waves_cap_a_percolating_payment_set)
{
    constexpr std::size_t kSenders = 30;
    constexpr std::size_t kDestinations = 60;
    constexpr std::size_t kCap = 24;

    TxTest env;
    std::vector<Account> senders;
    std::vector<Account> destinations;
    senders.reserve(kSenders);
    destinations.reserve(kDestinations);
    for (std::size_t i = 0; i < kSenders; ++i)
    {
        senders.emplace_back("ws" + std::to_string(i));
        env.createAccount(senders.back(), XRP(10000));
    }
    for (std::size_t i = 0; i < kDestinations; ++i)
    {
        destinations.emplace_back("wd" + std::to_string(i));
        env.createAccount(destinations.back(), XRP(10000));
    }
    env.close();
    auto const& base = env.getClosedLedger();

    beast::XorShiftEngine rng{2027};
    std::vector<std::uint32_t> next(kSenders);
    for (std::size_t i = 0; i < kSenders; ++i)
        next[i] = env.getAccountRoot(senders[i].id()).getSequence();
    std::vector<std::shared_ptr<STTx const>> txns;
    for (std::size_t i = 0; i < 6 * kSenders; ++i)
    {
        auto const s = i % kSenders;
        txns.push_back(payment(senders[s], destinations[rng() % kDestinations], XRP(1), next[s]++));
    }

    std::vector<std::size_t> all(txns.size());
    std::ranges::iota(all, std::size_t{0});
    auto const whole = conflictComponents(txns, all, base);
    auto const largestWhole = std::ranges::max(whole, {}, &std::vector<std::size_t>::size).size();
    ASSERT_GT(largestWhole, txns.size() / 2) << "the set must percolate";

    auto const unbounded = scheduleApply(txns, base);
    ASSERT_EQ(unbounded.waves.size(), 1u);
    EXPECT_EQ(unbounded.groups.size(), whole.size());

    auto const sched = scheduleApply(txns, base, kCap);
    ASSERT_GT(sched.waves.size(), 1u);
    EXPECT_EQ(sched.size(), txns.size());

    std::size_t position = 0;
    std::size_t group = 0;
    for (std::size_t w = 0; w < sched.waves.size(); ++w)
    {
        auto const& wave = sched.waves[w];
        EXPECT_EQ(wave.firstPosition, position);
        EXPECT_EQ(wave.firstGroup, group);
        ASSERT_GT(wave.endPosition, wave.firstPosition);
        position = wave.endPosition;
        group = wave.endGroup;

        std::vector<std::size_t> members(wave.endPosition - wave.firstPosition);
        std::ranges::iota(members, wave.firstPosition);
        auto expected = conflictComponents(txns, members, base);
        std::vector<std::vector<std::size_t>> actual;
        for (auto i = wave.firstGroup; i < wave.endGroup; ++i)
        {
            EXPECT_LE(sched.groups[i].txns.size(), kCap);
            actual.push_back(sched.groups[i].positions);
        }
        std::ranges::sort(expected);
        std::ranges::sort(actual);
        EXPECT_EQ(actual, expected) << "wave " << w;

        if (w + 1 < sched.waves.size())
        {
            members.push_back(wave.endPosition);
            auto const grown = conflictComponents(txns, members, base);
            EXPECT_GT(std::ranges::max(grown, {}, &std::vector<std::size_t>::size).size(), kCap)
                << "wave " << w << " closed early";
        }
    }
    EXPECT_EQ(position, txns.size());
    EXPECT_EQ(group, sched.groups.size());
}

// One worker gets no cap; more workers cap a group at an eighth of a worker's
// share of the transactions, and never below 256.
TEST(Schedule, group_cap_follows_workers)
{
    auto const unbounded = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(scheduleGroupCap(93'337, 0), unbounded);
    EXPECT_EQ(scheduleGroupCap(93'337, 1), unbounded);
    EXPECT_EQ(scheduleGroupCap(1'000, 8), 256u);
    EXPECT_EQ(scheduleGroupCap(93'337, 8), 1'459u);
    EXPECT_EQ(scheduleGroupCap(444'624, 8), 6'948u);
    EXPECT_EQ(scheduleGroupCap(444'624, 16), 3'474u);
}

TEST(Schedule, parallel_apply_is_on_unless_disabled)
{
    EXPECT_TRUE(parallelApplyEnabledFrom(nullptr));
    EXPECT_TRUE(parallelApplyEnabledFrom(""));
    EXPECT_TRUE(parallelApplyEnabledFrom("1"));
    EXPECT_FALSE(parallelApplyEnabledFrom("0"));
}

}  // namespace xrpl::test
