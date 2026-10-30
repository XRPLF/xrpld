// Differential tests for applySchedule / applyScheduled: applying a
// transaction set via its conflict-group schedule (each group isolated over the
// closed snapshot, write-sets merged) must yield a byte-identical account-state
// root to a serial canonical apply.
//
// Unlike a test routed through TxTest::close() (which re-canonicalizes by tx
// hash and so cannot observe a reordering), this test builds BOTH ledgers
// itself, so the comparison is real: if the scheduler ever placed two
// conflicting transactions in different groups, the roots would diverge here.

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/core/ServiceRegistry.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/Batch.h>
#include <xrpl/protocol_autogen/transactions/DelegateSet.h>
#include <xrpl/protocol_autogen/transactions/OfferCreate.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/tx/Schedule.h>
#include <xrpl/tx/apply.h>

#include <gtest/gtest.h>
#include <helpers/Account.h>
#include <helpers/IOU.h>
#include <helpers/TxTest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <ratio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <sys/resource.h>
#endif

namespace xrpl::test {

namespace {

std::shared_ptr<STTx const>
payment(Account const& from, Account const& to, STAmount const& amount, std::uint32_t seq)
{
    return transactions::PaymentBuilder{from, to, amount}
        .setSequence(seq)
        .setFee(XRPAmount{10})
        .build(from.pk(), from.sk())
        .getSTTx();
}

// An inner payment of a Batch: tfInnerBatchTxn, no fee and no signature.
STObject
innerPayment(Account const& from, Account const& to, STAmount const& amount, std::uint32_t seq)
{
    STObject obj = transactions::PaymentBuilder{from, to, amount}
                       .setSequence(seq)
                       .setFee(XRPAmount{0})
                       .setFlags(tfInnerBatchTxn)
                       .getSTObject();
    obj.setFieldVL(sfSigningPubKey, Slice{});
    Serializer s;
    obj.add(s);
    return STObject(SerialIter{s.slice()}, sfRawTransaction);
}

// Build a fresh ledger from `closed`, apply `txns` in the given exact order in a
// single accumulating view (the serial ground truth), and return its
// account-state root.
uint256
serialStateRoot(
    TxTest& env,
    Ledger const& closed,
    std::vector<std::shared_ptr<STTx const>> const& txns)
{
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto next = std::make_shared<Ledger>(closed, closeTime);
    {
        OpenView accum(&closed);
        for (auto const& tx : txns)
        {
            apply(
                env.getServiceRegistry(),
                accum,
                *tx,
                TapNone,
                env.getServiceRegistry().getJournal("apply"));
        }
        accum.apply(*next);
    }
    EXPECT_TRUE(next->setAccepted(closeTime, closed.header().closeTimeResolution, true));
    return next->header().accountHash;
}

// Build a fresh ledger from `closed`, apply `txns` via applyScheduled (grouped +
// merged), and return its account-state root, along with the schedule result.
std::pair<uint256, ScheduledApplyResult>
scheduledStateRoot(
    TxTest& env,
    Ledger const& closed,
    std::vector<std::shared_ptr<STTx const>> const& txns,
    unsigned workers = 1)
{
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto next = std::make_shared<Ledger>(closed, closeTime);
    auto const res = applyScheduled(
        env.getServiceRegistry(),
        closed,
        *next,
        txns,
        env.getServiceRegistry().getJournal("apply"),
        workers);
    EXPECT_TRUE(next->setAccepted(closeTime, closed.header().closeTimeResolution, true));
    return {next->header().accountHash, res};
}

// Serial ground truth for one pass: apply `txns` in order into a single view
// over `closed` with applyTransaction (as BuildLedger's first pass does), and
// return the accepted ledger with each transaction's outcome.
std::pair<std::shared_ptr<Ledger>, std::vector<ApplyTransactionResult>>
serialPass(
    TxTest& env,
    Ledger const& closed,
    std::vector<std::shared_ptr<STTx const>> const& txns,
    bool retryAssured)
{
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto next = std::make_shared<Ledger>(closed, closeTime);
    std::vector<ApplyTransactionResult> outcomes;
    {
        OpenView accum(&closed);
        for (auto const& tx : txns)
        {
            outcomes.push_back(applyTransaction(
                env.getServiceRegistry(),
                accum,
                *tx,
                retryAssured,
                TapNone,
                env.getServiceRegistry().getJournal("apply")));
        }
        accum.apply(*next);
    }
    EXPECT_TRUE(next->setAccepted(closeTime, closed.header().closeTimeResolution, true));
    return {next, outcomes};
}

// Scheduled counterpart of serialPass: schedule `txns` and apply the schedule.
std::pair<std::shared_ptr<Ledger>, ScheduledApplyResult>
scheduledPass(
    TxTest& env,
    Ledger const& closed,
    std::vector<std::shared_ptr<STTx const>> const& txns,
    bool retryAssured,
    unsigned workers,
    std::size_t maxGroup = std::numeric_limits<std::size_t>::max())
{
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto next = std::make_shared<Ledger>(closed, closeTime);
    auto const res = applySchedule(
        env.getServiceRegistry(),
        closed,
        *next,
        scheduleApply(txns, closed, maxGroup),
        retryAssured,
        env.getServiceRegistry().getJournal("apply"),
        workers);
    EXPECT_TRUE(next->setAccepted(closeTime, closed.header().closeTimeResolution, true));
    return {next, res};
}

// Forwards every call to `base`, counting the reads of each ledger entry key.
class CountingReadView final : public ReadView
{
public:
    explicit CountingReadView(ReadView const& base) : base_(base)
    {
    }

    // Reads of `key` through read() and exists().
    [[nodiscard]] std::size_t
    reads(uint256 const& key) const
    {
        std::scoped_lock const lock(mutex_);
        auto const it = reads_.find(key);
        return it == reads_.end() ? 0 : it->second;
    }

    [[nodiscard]] LedgerHeader const&
    header() const override
    {
        return base_.header();
    }

    [[nodiscard]] bool
    open() const override
    {
        return base_.open();
    }

    [[nodiscard]] Fees const&
    fees() const override
    {
        return base_.fees();
    }

    [[nodiscard]] Rules const&
    rules() const override
    {
        return base_.rules();
    }

    [[nodiscard]] bool
    exists(Keylet const& k) const override
    {
        count(k.key);
        return base_.exists(k);
    }

    [[nodiscard]] std::optional<key_type>
    succ(key_type const& key, std::optional<key_type> const& last) const override
    {
        return base_.succ(key, last);
    }

    [[nodiscard]] SLE::const_pointer
    read(Keylet const& k) const override
    {
        count(k.key);
        return base_.read(k);
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesBegin() const override
    {
        return base_.slesBegin();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesEnd() const override
    {
        return base_.slesEnd();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesUpperBound(key_type const& key) const override
    {
        return base_.slesUpperBound(key);
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsBegin() const override
    {
        return base_.txsBegin();
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsEnd() const override
    {
        return base_.txsEnd();
    }

    [[nodiscard]] bool
    txExists(key_type const& key) const override
    {
        return base_.txExists(key);
    }

    [[nodiscard]] TxType
    txRead(key_type const& key) const override
    {
        return base_.txRead(key);
    }

private:
    void
    count(uint256 const& key) const
    {
        std::scoped_lock const lock(mutex_);
        ++reads_[key];
    }

    ReadView const& base_;
    std::mutex mutable mutex_;
    std::unordered_map<uint256, std::size_t, beast::Uhash<>> mutable reads_;
};

}  // namespace

TEST(ScheduledApply, parallel_grouped_matches_serial)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f"), g("g");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f, &g})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    std::uint32_t const seqA = env.getAccountRoot(a.id()).getSequence();

    // Groups: {p1,p4} (source a, ordered), {p2}, {p3} — three independent groups.
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(7), seqA),
        payment(c, d, XRP(3), env.getAccountRoot(c.id()).getSequence()),
        payment(e, f, XRP(5), env.getAccountRoot(e.id()).getSequence()),
        payment(a, g, XRP(2), seqA + 1),
    };

    auto const serialRoot = serialStateRoot(env, closed, txns);
    auto const [scheduledRoot, res] = scheduledStateRoot(env, closed, txns);

    EXPECT_FALSE(res.fullySerial);
    EXPECT_EQ(res.groupCount, 3u);
    EXPECT_EQ(res.applied, 4u);

    // The state root must be non-trivial (real accounts changed) AND identical
    // regardless of the parallel grouping — the determinism guarantee.
    EXPECT_NE(serialRoot, uint256{});
    EXPECT_EQ(serialRoot, scheduledRoot);
}

TEST(ScheduledApply, threaded_matches_serial_across_many_groups)
{
    TxTest env;
    // 24 accounts -> 12 disjoint payment pairs -> 12 independent groups, applied
    // across a thread pool. Repeated to give nondeterminism/races a chance to
    // surface. (A clean unit pass is necessary, not sufficient, for production —
    // see applyScheduled's note on certification.)
    constexpr int kPairs = 12;
    std::vector<Account> accts;
    accts.reserve(kPairs * 2);
    for (int i = 0; i < kPairs * 2; ++i)
        accts.emplace_back("acct" + std::to_string(i));
    for (auto const& a : accts)
        env.createAccount(a, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    std::vector<std::shared_ptr<STTx const>> txns;
    for (int p = 0; p < kPairs; ++p)
    {
        auto const& from = accts[2 * p];
        auto const& to = accts[(2 * p) + 1];
        txns.push_back(payment(from, to, XRP(p + 1), env.getAccountRoot(from.id()).getSequence()));
    }

    auto const serialRoot = serialStateRoot(env, closed, txns);
    EXPECT_NE(serialRoot, uint256{});

    for (int iter = 0; iter < 8; ++iter)
    {
        auto const [threadedRoot, res] = scheduledStateRoot(env, closed, txns, /*workers=*/8);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, static_cast<std::size_t>(kPairs));
        EXPECT_EQ(res.applied, static_cast<std::size_t>(kPairs));
        EXPECT_EQ(threadedRoot, serialRoot) << "threaded apply diverged on iteration " << iter;
    }
}

TEST(ScheduledApply, global_transaction_wave_matches_serial)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), gw("gw");
    IOU const usd("USD", gw);
    for (auto const* acct : {&a, &b, &c, &d, &gw})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seqB = env.getAccountRoot(b.id()).getSequence();

    // An OfferCreate is touchesGlobal, so it applies in a wave of its own
    // between the payments before and after it.
    auto const offer = transactions::OfferCreateBuilder{a, usd.amount(10), XRP(10)}
                           .setSequence(env.getAccountRoot(a.id()).getSequence())
                           .setFee(XRPAmount{10})
                           .build(a.pk(), a.sk())
                           .getSTTx();
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(b, gw, XRP(1), seqB),
        payment(c, d, XRP(1), env.getAccountRoot(c.id()).getSequence()),
        offer,
        payment(b, a, XRP(1), seqB + 1),
    };

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);
    for (unsigned const workers : {1u, 4u})
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, true, workers);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, 4u);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_NE(serial->header().accountHash, closed.header().accountHash);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
    }
}

namespace {

// A SetFee pseudo-transaction for the ledger after `closed`, valid under its rules.
std::shared_ptr<STTx const>
setFee(Ledger const& closed)
{
    auto const& rules = closed.rules();
    return std::make_shared<STTx const>(ttFEE, [&](STObject& obj) {
        obj.setAccountID(sfAccount, AccountID());
        obj.setFieldU32(sfLedgerSequence, closed.header().seq + 1);
        if (rules.enabled(featureXRPFees))
        {
            obj.setFieldAmount(sfBaseFeeDrops, XRPAmount{20});
            obj.setFieldAmount(sfReserveBaseDrops, XRPAmount{1'000'000});
            obj.setFieldAmount(sfReserveIncrementDrops, XRPAmount{200'000});
        }
        else
        {
            obj.setFieldU64(sfBaseFee, 20);
            obj.setFieldU32(sfReserveBase, 1'000'000);
            obj.setFieldU32(sfReserveIncrement, 200'000);
            obj.setFieldU32(sfReferenceFeeUnits, 10);
        }
        if (rules.enabled(featureSmartEscrow))
        {
            obj.setFieldU32(sfGasLimit, 1'000);
            obj.setFieldU32(sfBytecodeSizeLimit, 1'000);
            obj.setFieldU32(sfGasPrice, kMinGasPrice);
        }
    });
}

}  // namespace

// The ledger after a flag ledger carries the SetFee and EnableAmendment
// pseudo-transactions among the payments; the payments still apply in
// independent groups and the ledger matches a serial pass.
TEST(ScheduledApply, pseudo_transaction_keeps_the_scheduled_pass)
{
    TxTest env;
    constexpr int kPairs = 8;
    std::vector<Account> accts;
    accts.reserve(kPairs * 2);
    for (int i = 0; i < kPairs * 2; ++i)
        accts.emplace_back("ps" + std::to_string(i));
    for (auto const& a : accts)
        env.createAccount(a, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const fee = setFee(closed);
    std::vector<std::shared_ptr<STTx const>> txns;
    for (int p = 0; p < kPairs; ++p)
    {
        if (p == kPairs / 2)
            txns.push_back(fee);
        auto const& from = accts[2 * p];
        auto const& to = accts[(2 * p) + 1];
        txns.push_back(payment(from, to, XRP(p + 1), env.getAccountRoot(from.id()).getSequence()));
    }

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);
    ASSERT_EQ(
        std::ranges::count(serialOutcomes, ApplyTransactionResult::Success),
        static_cast<std::ptrdiff_t>(txns.size()));
    ASSERT_TRUE(serial->read(keylet::feeSettings()));

    for (unsigned const workers : {1u, 4u})
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, true, workers);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, txns.size());
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
    }
}

TEST(ScheduledApply, transaction_tree_matches_serial)
{
    TxTest env;
    constexpr int kPairs = 6;
    std::vector<Account> accts;
    accts.reserve(kPairs * 2);
    for (int i = 0; i < kPairs * 2; ++i)
        accts.emplace_back("tt" + std::to_string(i));
    for (auto const& a : accts)
        env.createAccount(a, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    std::vector<std::shared_ptr<STTx const>> txns;
    for (int p = 0; p < kPairs; ++p)
    {
        auto const& from = accts[2 * p];
        auto const& to = accts[(2 * p) + 1];
        auto const seq = env.getAccountRoot(from.id()).getSequence();
        txns.push_back(payment(from, to, XRP(p + 1), seq));
        txns.push_back(payment(from, to, XRP(1), seq + 1));
    }

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, false);

    for (unsigned const workers : {1u, 4u})
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, false, workers);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, static_cast<std::size_t>(kPairs));
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        // The transaction tree holds each transaction's metadata, including its
        // TransactionIndex, so this is equal only if the indices match serial.
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);

        for (auto const& tx : txns)
        {
            auto const [stx, meta] = scheduled->txRead(tx->getTransactionID());
            auto const [serialTx, serialMeta] = serial->txRead(tx->getTransactionID());
            ASSERT_TRUE(meta && serialMeta);
            EXPECT_EQ(
                meta->getFieldU32(sfTransactionIndex), serialMeta->getFieldU32(sfTransactionIndex));
        }
    }
}

// A Batch's inner transactions take the TransactionIndex values after the Batch, so a pass with
// a Batch applies serially and every index and the transaction tree equal a serial pass.
TEST(ScheduledApply, batch_inner_indices_match_serial)
{
    TxTest env{allFeatures() | featureBatchV1_1};
    ASSERT_TRUE(env.isEnabled(featureBatchV1_1));
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seqC = env.getAccountRoot(c.id()).getSequence();
    STArray raw(sfRawTransactions, 2);
    raw.push_back(innerPayment(c, d, XRP(2), seqC + 1));
    raw.push_back(innerPayment(c, e, XRP(3), seqC + 2));
    auto const batch = transactions::BatchBuilder{c, raw, seqC, XRPAmount{40}}
                           .setFlags(tfAllOrNothing)
                           .build(c.pk(), c.sk())
                           .getSTTx();
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(1), env.getAccountRoot(a.id()).getSequence()),
        batch,
        payment(e, f, XRP(1), env.getAccountRoot(e.id()).getSequence()),
    };

    // Every transaction the ledger holds: the three in the input and the Batch's two inner ones.
    std::vector<uint256> ids;
    ids.reserve(txns.size() + batch->getBatchTransactions().size());
    for (auto const& tx : txns)
        ids.push_back(tx->getTransactionID());
    for (auto const& inner : batch->getBatchTransactions())
        ids.push_back(inner->getTransactionID());
    ASSERT_EQ(ids.size(), 5u);

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);
    ASSERT_EQ(std::ranges::count(serialOutcomes, ApplyTransactionResult::Success), 3);
    for (auto const& id : ids)
        ASSERT_TRUE(serial->txExists(id));

    for (unsigned const workers : {1u, 4u})
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, true, workers);
        EXPECT_TRUE(res.fullySerial);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
        for (auto const& id : ids)
        {
            auto const [stx, meta] = scheduled->txRead(id);
            auto const [serialTx, serialMeta] = serial->txRead(id);
            ASSERT_TRUE(meta && serialMeta);
            EXPECT_EQ(
                meta->getFieldU32(sfTransactionIndex), serialMeta->getFieldU32(sfTransactionIndex));
        }
    }
}

TEST(ScheduledApply, retry_and_fail_outcomes_match_serial_pass)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f");
    for (auto const* acct : {&a, &b, &c, &d, &e, &f})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seqA = env.getAccountRoot(a.id()).getSequence();
    auto const seqC = env.getAccountRoot(c.id()).getSequence();
    auto const seqE = env.getAccountRoot(e.id()).getSequence();

    std::vector<std::shared_ptr<STTx const>> const txns{
        // Applies.
        payment(a, b, XRP(1), seqA),
        // Sequence gap: terPRE_SEQ, retried in a later pass.
        payment(a, b, XRP(1), seqA + 2),
        // Past sequence: tefPAST_SEQ, never retried in this ledger.
        payment(c, d, XRP(1), seqC - 1),
        // Unfunded: tec on a retry pass is not applied, so it is retried.
        payment(e, f, XRP(1000000), seqE),
    };

    for (bool const retryAssured : {true, false})
    {
        auto const [serial, serialOutcomes] = serialPass(env, closed, txns, retryAssured);
        auto const [scheduled, res] = scheduledPass(env, closed, txns, retryAssured, 4);

        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
    }

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);
    EXPECT_EQ(serialOutcomes[0], ApplyTransactionResult::Success);
    EXPECT_EQ(serialOutcomes[1], ApplyTransactionResult::Retry);
    EXPECT_EQ(serialOutcomes[2], ApplyTransactionResult::Fail);
    EXPECT_EQ(serialOutcomes[3], ApplyTransactionResult::Retry);
}

TEST(ScheduledApply, open_view_matches_serial_open_pass)
{
    // Over an open view of the closed ledger the groups apply as open-ledger views, which
    // record transactions without metadata.
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f");
    std::vector<Account const*> const accounts{&a, &b, &c, &d, &e, &f};
    for (auto const* acct : accounts)
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seqA = env.getAccountRoot(a.id()).getSequence();
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(7), seqA),
        payment(c, d, XRP(3), env.getAccountRoot(c.id()).getSequence()),
        payment(e, f, XRP(5), env.getAccountRoot(e.id()).getSequence()),
        payment(a, b, XRP(2), seqA + 1),
    };

    auto& registry = env.getServiceRegistry();
    auto const j = registry.getJournal("apply");
    OpenView serial(kOpenLedger, &closed, closed.rules());
    std::vector<ApplyTransactionResult> serialOutcomes;
    serialOutcomes.reserve(txns.size());
    for (auto const& tx : txns)
        serialOutcomes.push_back(applyTransaction(registry, serial, *tx, true, TapNone, j));

    OpenView const base(kOpenLedger, &closed, closed.rules());
    OpenView to(kOpenLedger, &closed, closed.rules());
    auto const res = applySchedule(registry, base, to, scheduleApply(txns, base), true, j, 4);

    EXPECT_FALSE(res.fullySerial);
    EXPECT_EQ(res.groupCount, 3u);
    EXPECT_EQ(res.outcomes, serialOutcomes);
    EXPECT_EQ(to.txCount(), serial.txCount());
    for (auto const& tx : txns)
    {
        auto const [stx, meta] = to.txRead(tx->getTransactionID());
        EXPECT_TRUE(stx);
        EXPECT_FALSE(meta);
    }
    for (auto const* acct : accounts)
    {
        auto const want = serial.read(keylet::account(acct->id()));
        auto const got = to.read(keylet::account(acct->id()));
        ASSERT_TRUE(want && got);
        EXPECT_EQ(got->getFieldAmount(sfBalance), want->getFieldAmount(sfBalance));
        EXPECT_EQ(got->getFieldU32(sfSequence), want->getFieldU32(sfSequence));
    }
}

TEST(ScheduledApply, shared_delegatee_matches_serial)
{
    // Two delegators authorizing one delegatee both write the delegatee's owner
    // directory, so the two DelegateSets must not apply in separate groups.
    TxTest env;
    Account const alice("alice"), bob("bob"), carol("carol");
    for (auto const* acct : {&alice, &bob, &carol})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    STArray permissions(1);
    permissions.push_back(STObject::makeInnerObject(sfPermission));
    permissions.back().setFieldU32(sfPermissionValue, ttPAYMENT + 1);
    auto const delegateSet = [&](Account const& from) {
        return transactions::DelegateSetBuilder{from, bob.id(), permissions}
            .setSequence(env.getAccountRoot(from.id()).getSequence())
            .setFee(XRPAmount{10})
            .build(from.pk(), from.sk())
            .getSTTx();
    };
    std::vector<std::shared_ptr<STTx const>> const txns{delegateSet(alice), delegateSet(carol)};

    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);
    auto const [scheduled, res] = scheduledPass(env, closed, txns, true, 2);

    EXPECT_EQ(serialOutcomes[0], ApplyTransactionResult::Success);
    EXPECT_EQ(serialOutcomes[1], ApplyTransactionResult::Success);
    EXPECT_EQ(res.outcomes, serialOutcomes);
    EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
    EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
}

TEST(ScheduledApply, declared_entries_read_once_from_closed)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e"), f("f");
    std::vector<Account const*> const accounts{&a, &b, &c, &d, &e, &f};
    for (auto const* acct : accounts)
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seq = [&](Account const& acct) {
        return env.getAccountRoot(acct.id()).getSequence();
    };

    // Two groups, {a, b, c} and {d, e, f}; every account is in two transactions.
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(1), seq(a)),
        payment(a, c, XRP(2), seq(a) + 1),
        payment(b, c, XRP(3), seq(b)),
        payment(d, e, XRP(4), seq(d)),
        payment(e, f, XRP(5), seq(e)),
        payment(f, d, XRP(6), seq(f)),
    };
    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);

    for (unsigned const workers : {1u, 4u})
    {
        CountingReadView const counted(closed);
        auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
        auto next = std::make_shared<Ledger>(closed, closeTime);
        auto const res = applySchedule(
            env.getServiceRegistry(),
            counted,
            *next,
            scheduleApply(txns, closed),
            true,
            env.getServiceRegistry().getJournal("apply"),
            workers);
        ASSERT_TRUE(next->setAccepted(closeTime, closed.header().closeTimeResolution, true));

        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, 2u);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(next->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(next->header().txHash, serial->header().txHash);
        // The groups read each declared AccountRoot from the map filled before them.
        for (auto const* acct : accounts)
        {
            EXPECT_EQ(counted.reads(keylet::account(acct->id()).key), 1u)
                << acct->name() << " with " << workers << " workers";
        }
    }
}

// A wave reads what the waves before it wrote: b can pay c only with a's
// payment, and c can pay a only with b's, while each lands in a later wave.
TEST(ScheduledApply, later_waves_read_earlier_waves)
{
    TxTest env;
    Account const a("a"), b("b"), c("c"), d("d"), e("e");
    for (auto const* acct : {&a, &b, &c, &d, &e})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    auto const seq = [&](Account const& acct) {
        return env.getAccountRoot(acct.id()).getSequence();
    };
    std::vector<std::shared_ptr<STTx const>> const txns{
        payment(a, b, XRP(9000), seq(a)),
        payment(b, c, XRP(15000), seq(b)),
        payment(d, e, XRP(1), seq(d)),
        payment(c, a, XRP(20000), seq(c)),
    };
    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);

    for (unsigned const workers : {1u, 4u})
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, true, workers, 1);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.groupCount, 4u);
        EXPECT_EQ(res.applied, 4u);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
        // c received b's payment and paid a, so b had a's payment first.
        auto const sle = scheduled->read(keylet::account(c.id()));
        ASSERT_TRUE(sle);
        EXPECT_EQ(
            sle->getFieldAmount(sfBalance), XRP(10000) + XRP(15000) - XRP(20000) - XRPAmount{10});
    }
}

// Many senders paying many destinations, split into waves, on a pool: the
// outcomes, the state and the transaction tree are the serial pass's.
TEST(ScheduledApply, waves_match_serial_pass)
{
    constexpr std::size_t kSenders = 24;
    constexpr std::size_t kDestinations = 48;

    TxTest env;
    std::vector<Account> senders;
    std::vector<Account> destinations;
    senders.reserve(kSenders);
    destinations.reserve(kDestinations);
    for (std::size_t i = 0; i < kSenders; ++i)
    {
        senders.emplace_back("vs" + std::to_string(i));
        env.createAccount(senders.back(), XRP(10000));
    }
    for (std::size_t i = 0; i < kDestinations; ++i)
    {
        destinations.emplace_back("vd" + std::to_string(i));
        env.createAccount(destinations.back(), XRP(10000));
    }
    env.close();
    auto const& closed = *env.getClosedLedgerPtr();

    beast::XorShiftEngine rng{2028};
    std::vector<std::uint32_t> next(kSenders);
    for (std::size_t i = 0; i < kSenders; ++i)
        next[i] = env.getAccountRoot(senders[i].id()).getSequence();
    std::vector<std::shared_ptr<STTx const>> txns;
    for (std::size_t i = 0; i < 6 * kSenders; ++i)
    {
        auto const s = i % kSenders;
        txns.push_back(payment(
            senders[s], destinations[rng() % kDestinations], XRP(1 + (rng() % 3000)), next[s]++));
    }
    auto const [serial, serialOutcomes] = serialPass(env, closed, txns, true);

    for (int iter = 0; iter < 4; ++iter)
    {
        auto const [scheduled, res] = scheduledPass(env, closed, txns, true, 8, 16);
        EXPECT_FALSE(res.fullySerial);
        EXPECT_EQ(res.outcomes, serialOutcomes);
        EXPECT_EQ(scheduled->header().accountHash, serial->header().accountHash);
        EXPECT_EQ(scheduled->header().txHash, serial->header().txHash);
    }
    EXPECT_GT(scheduleApply(txns, closed, 16).waves.size(), 1u);
}

// Throughput benchmark: time applyScheduled over many disjoint payments at
// increasing worker counts. Run explicitly:
//   xrpl.test.tx --gtest_filter='ScheduledApply.ThroughputBenchmark'
// Build type matters enormously — Debug numbers (assertions on, unoptimized) are
// directional only; use a Release build for representative figures.
TEST(ScheduledApply, throughput_benchmark)
{
    constexpr int kPairs = 400;  // -> kPairs independent groups, 2*kPairs accounts
    constexpr int kReps = 5;

    TxTest env;
    std::vector<Account> accts;
    accts.reserve(kPairs * 2);
    for (int i = 0; i < kPairs * 2; ++i)
        accts.emplace_back("ba" + std::to_string(i));
    // Fund in batches with a single close per batch (createAccount closes each).
    for (auto const& a : accts)
        env.createAccount(a, XRP(10000));
    env.close();

    auto const& closed = *env.getClosedLedgerPtr();
    std::vector<std::shared_ptr<STTx const>> txns;
    txns.reserve(kPairs);
    for (int p = 0; p < kPairs; ++p)
    {
        txns.push_back(payment(
            accts[2 * p],
            accts[(2 * p) + 1],
            XRP(1),
            env.getAccountRoot(accts[2 * p].id()).getSequence()));
    }

    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto bestNanos = [&](unsigned workers) {
        long long best = -1;
        for (int r = 0; r < kReps; ++r)
        {
            auto next = std::make_shared<Ledger>(closed, closeTime);
            auto const t0 = std::chrono::steady_clock::now();
            auto const res = applyScheduled(
                env.getServiceRegistry(),
                closed,
                *next,
                txns,
                env.getServiceRegistry().getJournal("bench"),
                workers);
            auto const t1 = std::chrono::steady_clock::now();
            EXPECT_EQ(res.applied, static_cast<std::size_t>(kPairs));
            auto const ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
            if (best < 0 || ns < best)
                best = ns;
        }
        return best;
    };

    std::println(
        "\n=== applyScheduled throughput: {} disjoint payments (best of {}) ===", kPairs, kReps);
    long long base = 0;
    for (unsigned const w : {1u, 2u, 4u, 8u})
    {
        auto const ns = bestNanos(w);
        if (w == 1)
            base = ns;
        std::println(
            "  workers={}: {:8.3f} ms total, {:7.1f} us/tx, speedup {:.2f}x",
            w,
            ns / 1e6,
            ns / 1e3 / kPairs,
            base / double(ns));
    }
    std::println("(build type dominates these numbers; Debug is directional only)");
}

namespace {

// Peak resident set size of this process so far, in MiB (0 where unsupported).
double
peakRssMiB()
{
#ifdef __APPLE__
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0);
#elifdef __linux__
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_maxrss) / 1024.0;
#else
    return 0.0;
#endif
}

// Writes a funded AccountRoot for `account` straight into `ledger`.
void
fund(Ledger& ledger, Account const& account)
{
    auto sle = std::make_shared<SLE>(keylet::account(account.id()));
    sle->setAccountID(sfAccount, account.id());
    sle->setFieldAmount(sfBalance, STAmount(XRP(10000)));
    sle->setFieldU32(sfSequence, 1);
    ledger.rawInsert(sle);
}

// A ledger over the TxTest closed ledger holding `pairs` funded sender and
// receiver accounts, and one payment per pair.
std::pair<std::shared_ptr<Ledger>, std::vector<std::shared_ptr<STTx const>>>
fundedPairs(TxTest& env, int pairs, std::string const& prefix)
{
    auto const& closed = *env.getClosedLedgerPtr();
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto ledger = std::make_shared<Ledger>(closed, closeTime);
    std::vector<std::shared_ptr<STTx const>> txns;
    txns.reserve(pairs);
    for (int i = 0; i < pairs; ++i)
    {
        Account const from(prefix + "f" + std::to_string(i), KeyType::Ed25519);
        Account const to(prefix + "t" + std::to_string(i), KeyType::Ed25519);
        fund(*ledger, from);
        fund(*ledger, to);
        txns.push_back(payment(from, to, XRP(1), 1));
    }
    return {ledger, txns};
}

}  // namespace

// applyScheduled over ~15,000 independent payments, one conflict group each, so
// ~15,000 group OpenViews are alive together until the merge. Disabled for its
// length; run explicitly:
//   xrpl_tests --gtest_also_run_disabled_tests
//       --gtest_filter='ScheduledApply.DISABLED_many_groups_benchmark'
// Debug numbers are directional only.
TEST(ScheduledApply, DISABLED_many_groups_benchmark)
{
    constexpr int kPayments = 15000;

    TxTest env;
    auto const [closed, txns] = fundedPairs(env, kPayments, "g");

    auto const rssBefore = peakRssMiB();
    auto const t0 = std::chrono::steady_clock::now();
    OpenView to(&*closed);
    auto const res = applyScheduled(
        env.getServiceRegistry(), *closed, to, txns, env.getServiceRegistry().getJournal("bench"));
    auto const t1 = std::chrono::steady_clock::now();
    EXPECT_EQ(res.applied, static_cast<std::size_t>(kPayments));
    EXPECT_EQ(res.groupCount, static_cast<std::size_t>(kPayments));
    EXPECT_FALSE(res.fullySerial);

    auto const ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::println("\n=== applyScheduled: {} payments, {} groups ===", kPayments, res.groupCount);
    std::println(
        "  {:10.1f} ms total, {:7.1f} us/group, peak RSS {:.0f} MiB before, {:.0f} MiB after",
        ms,
        ms * 1e3 / static_cast<double>(res.groupCount),
        rssBefore,
        peakRssMiB());
    std::println("(build type dominates these numbers; Debug is directional only)");
}

// Payments from 3,000 senders to random ones of 10,000 destinations, R24's
// ledger 1002 (93,337 payments, ~30,000 senders, 100,000 destinations) at a
// tenth of the size: one group holds most of them unless the group cap splits
// the pass into waves. Disabled for its length; run explicitly:
//   xrpl_tests --gtest_also_run_disabled_tests
//       --gtest_filter='ScheduledApply.DISABLED_percolating_waves_benchmark'
// Debug numbers are directional only.
TEST(ScheduledApply, DISABLED_percolating_waves_benchmark)
{
    constexpr std::size_t kSenders = 3'000;
    constexpr std::size_t kDestinations = 10'000;
    constexpr std::size_t kPayments = 9'334;
    constexpr unsigned kWorkers = 8;
    constexpr int kReps = 3;

    TxTest env;
    auto const& parent = *env.getClosedLedgerPtr();
    auto const closeTime = env.getCloseTime() + parent.header().closeTimeResolution;
    auto const closed = std::make_shared<Ledger>(parent, closeTime);
    std::vector<Account> senders;
    senders.reserve(kSenders);
    for (std::size_t i = 0; i < kSenders; ++i)
    {
        senders.emplace_back("ps" + std::to_string(i), KeyType::Ed25519);
        fund(*closed, senders.back());
    }
    std::vector<Account> destinations;
    destinations.reserve(kDestinations);
    for (std::size_t i = 0; i < kDestinations; ++i)
    {
        destinations.emplace_back("pd" + std::to_string(i), KeyType::Ed25519);
        fund(*closed, destinations.back());
    }
    beast::XorShiftEngine rng{2029};
    std::vector<std::shared_ptr<STTx const>> txns;
    txns.reserve(kPayments);
    for (std::size_t i = 0; i < kPayments; ++i)
    {
        txns.push_back(payment(
            senders[i % kSenders],
            destinations[rng() % kDestinations],
            XRP(1),
            static_cast<std::uint32_t>(1 + (i / kSenders))));
    }

    std::println(
        "\n=== applySchedule: {} payments, {} senders, {} destinations, {} workers (best of {}) "
        "===",
        kPayments,
        kSenders,
        kDestinations,
        kWorkers,
        kReps);
    for (auto const maxGroup :
         {std::numeric_limits<std::size_t>::max(), scheduleGroupCap(kPayments, kWorkers)})
    {
        auto const sched = scheduleApply(txns, *closed, maxGroup);
        std::size_t largest = 0;
        for (auto const& g : sched.groups)
            largest = std::max(largest, g.txns.size());
        ScheduledApplyResult best;
        for (int r = 0; r < kReps; ++r)
        {
            OpenView to(&*closed);
            auto res = applySchedule(
                env.getServiceRegistry(),
                *closed,
                to,
                sched,
                true,
                env.getServiceRegistry().getJournal("bench"),
                kWorkers);
            EXPECT_EQ(res.applied, kPayments);
            if (r == 0 || res.groupsUs < best.groupsUs)
                best = std::move(res);
        }
        std::println(
            "  cap {:>20}: {} waves, {} groups, largest {:>5}; fill {:8.1f} ms, groups {:8.1f} ms, "
            "merge {:7.1f} ms",
            maxGroup,
            sched.waves.size(),
            sched.groups.size(),
            largest,
            best.fillUs / 1e3,
            best.groupsUs / 1e3,
            best.mergeUs / 1e3);
    }
    std::println("(build type dominates these numbers; Debug is directional only)");
}

// A fresh 50-payment OpenView sandbox over a closed ledger, built, applied and
// destroyed per rep. Run explicitly:
//   xrpl_tests --gtest_filter='ScheduledApply.sandbox_batch_benchmark'
// Debug numbers are directional only.
TEST(ScheduledApply, sandbox_batch_benchmark)
{
    constexpr int kPayments = 50;
    constexpr int kReps = 100;

    TxTest env;
    auto const [closed, txns] = fundedPairs(env, kPayments, "s");
    auto const journal = env.getServiceRegistry().getJournal("bench");

    std::vector<double> us;
    us.reserve(kReps);
    for (int rep = 0; rep < kReps; ++rep)
    {
        auto const t0 = std::chrono::steady_clock::now();
        {
            OpenView sandbox(&*closed);
            for (auto const& tx : txns)
            {
                EXPECT_TRUE(
                    apply(env.getServiceRegistry(), sandbox, *tx, TapNone, journal).applied);
            }
        }
        auto const t1 = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::ranges::sort(us);
    std::println("\n=== OpenView sandbox: {} payments (median of {}) ===", kPayments, kReps);
    std::println("  {:10.1f} us per sandbox", us[us.size() / 2]);
    std::println("(build type dominates these numbers; Debug is directional only)");
}

}  // namespace xrpl::test
