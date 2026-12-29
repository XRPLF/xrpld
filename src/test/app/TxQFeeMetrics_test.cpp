#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/fee.h>
#include <test/jtx/multisign.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/misc/TxQ.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/Units.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

/**
 * A view over a Ledger that counts how many transactions it hands out through
 * `txs` (each with its metadata) and through forEachTx (without).
 */
class CountingView : public ReadView
{
    Ledger const& base_;

    class CountingIter : public TxsType::IterBase
    {
        std::unique_ptr<TxsType::IterBase> impl_;
        std::size_t* reads_;

    public:
        CountingIter(std::unique_ptr<TxsType::IterBase> impl, std::size_t* reads)
            : impl_(std::move(impl)), reads_(reads)
        {
        }

        [[nodiscard]] std::unique_ptr<TxsType::IterBase>
        copy() const override
        {
            return std::make_unique<CountingIter>(impl_->copy(), reads_);
        }

        [[nodiscard]] bool
        equal(TxsType::IterBase const& other) const override
        {
            auto const* p = dynamic_cast<CountingIter const*>(&other);
            return p != nullptr && impl_->equal(*p->impl_);
        }

        void
        increment() override
        {
            impl_->increment();
        }

        [[nodiscard]] TxsType::value_type
        dereference() const override
        {
            ++*reads_;
            return impl_->dereference();
        }
    };

public:
    mutable std::size_t withMeta = 0;
    mutable std::size_t withoutMeta = 0;

    explicit CountingView(Ledger const& base) : base_(base)
    {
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
        return std::make_unique<CountingIter>(base_.txsBegin(), &withMeta);
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsEnd() const override
    {
        return std::make_unique<CountingIter>(base_.txsEnd(), &withMeta);
    }

    [[nodiscard]] bool
    txExists(key_type const& key) const override
    {
        return base_.txExists(key);
    }

    [[nodiscard]] TxType
    txRead(key_type const& key) const override
    {
        ++withMeta;
        return base_.txRead(key);
    }

    void
    forEachTx(std::function<void(STTx const&)> const& f, ParsedTxs const* parsed) const override
    {
        base_.forEachTx(
            [&](STTx const& tx) {
                ++withoutMeta;
                f(tx);
            },
            parsed);
    }
};

}  // namespace

/**
 * TxQ fee metrics over a closed ledger: the median fee level and the expected
 * transaction count TxQ::processClosedLedger derives from the ledger's
 * transactions.
 */
class TxQFeeMetrics_test : public beast::unit_test::Suite
{
    // Fee levels of the six transactions submitted below, in drops paid per
    // drop of base fee times TxQ::kBaseLevel (256).
    static constexpr std::uint64_t kExpectedMedian = (512'000 + 384'000 + 1) / 2;

    void
    testKnownAnswer()
    {
        testcase("median fee level of a ledger of mixed transactions");
        using namespace jtx;
        Env env(*this);
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"}, dave{"dave"}, erin{"erin"},
            frank{"frank"}, bogie{"bogie"}, demon{"demon"};
        env.fund(XRP(100'000), alice, bob, carol, dave, erin, frank, bogie, demon);
        env.close();
        env(signers(dave, 2, {{bogie, 1}, {demon, 1}}));
        env.close();

        auto const before = env.app().getTxQ().getMetrics(*env.current());

        // Base fee 10 drops; a two-signer multisign has base fee 30.
        env(pay(alice, bob, XRP(1)), Fee(10'000));         // level 256,000
        env(pay(bob, carol, XRP(1)), Fee(20'000));         // level 512,000
        env(noop(carol), Fee(30'000));                     // level 768,000
        env(noop(dave), Msig(bogie, demon), Fee(60'000));  // level 512,000
        env(pay(erin, alice, XRP(1)), Fee(5'000));         // level 128,000
        env(pay(frank, alice, XRP(1)), Fee(15'000));       // level 384,000
        env.close();

        auto const after = env.app().getTxQ().getMetrics(*env.current());
        BEAST_EXPECT(after.medFeeLevel == FeeLevel64{kExpectedMedian});
        BEAST_EXPECT(after.txPerLedger == before.txPerLedger);
        BEAST_EXPECT(after.referenceFeeLevel == FeeLevel64{TxQ::kBaseLevel});
    }

    void
    testUnparsableLeaf()
    {
        testcase("a transaction leaf that fails to parse is left out of the median");
        using namespace jtx;
        Env env(*this);
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(100'000), alice, bob);
        env.close();

        // A closed ledger of three payments, each with metadata of no fields, and one leaf whose
        // transaction is a single zero byte.
        auto const closed = env.app().getLedgerMaster().getClosedLedger();
        auto ledger = std::make_shared<Ledger>(
            *closed, closed->header().closeTime + closed->header().closeTimeResolution);
        auto const aliceSeq = env.seq(alice);
        std::vector<std::uint64_t> const fees{40'000, 50'000, 60'000};
        for (std::size_t i = 0; i < fees.size(); ++i)
        {
            auto const jt = env.jt(pay(alice, bob, XRP(1)), Fee(fees[i]), Seq(aliceSeq + i));
            auto const txn = std::make_shared<Serializer const>(jt.stx->getSerializer());
            ledger->rawTxInsert(
                jt.stx->getTransactionID(), txn, std::make_shared<Serializer const>());
        }
        auto garbage = std::make_shared<Serializer>();
        garbage->add8(0);
        ledger->rawTxInsert(TxID{1}, garbage, std::make_shared<Serializer const>());

        auto& txq = env.app().getTxQ();
        try
        {
            txq.processClosedLedger(env.app(), *ledger, false);
            // Levels 1,024,000, 1,280,000 and 1,536,000; the median is the second.
            auto const median = txq.getMetrics(*env.current()).medFeeLevel;
            BEAST_EXPECTS(median == FeeLevel64{1'280'000}, to_string(median));
        }
        catch (std::exception const& e)
        {
            fail(std::string{"processClosedLedger threw on an unparsable leaf: "} + e.what());
        }
    }

    void
    testMetadataNotRead()
    {
        testcase("fee metrics read no transaction metadata");
        using namespace jtx;
        Env env(*this);
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(100'000), alice, bob);
        env.close();

        // A closed ledger whose transactions carry metadata that does not parse.
        auto const closed = env.app().getLedgerMaster().getClosedLedger();
        auto ledger = std::make_shared<Ledger>(
            *closed, closed->header().closeTime + closed->header().closeTimeResolution);
        auto const aliceSeq = env.seq(alice);
        std::vector<std::uint64_t> const fees{10'000, 20'000, 30'000};
        for (std::size_t i = 0; i < fees.size(); ++i)
        {
            auto const jt = env.jt(pay(alice, bob, XRP(1)), Fee(fees[i]), Seq(aliceSeq + i));
            auto const txn = std::make_shared<Serializer const>(jt.stx->getSerializer());
            auto meta = std::make_shared<Serializer>();
            meta->add8(0);
            ledger->rawTxInsert(jt.stx->getTransactionID(), txn, meta);
        }

        auto& txq = env.app().getTxQ();
        try
        {
            txq.processClosedLedger(env.app(), *ledger, false);
            BEAST_EXPECT(txq.getMetrics(*env.current()).medFeeLevel == FeeLevel64{512'000});
        }
        catch (std::exception const& e)
        {
            fail(std::string{"processClosedLedger read metadata: "} + e.what());
        }
    }

    void
    testCountingView()
    {
        testcase("fee metrics take transactions without metadata");
        using namespace jtx;
        Env env(*this);
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(100'000), alice, bob);
        env.close();
        for (int i = 0; i < 5; ++i)
            env(pay(alice, bob, XRP(1)), Fee(10'000 * (i + 1)));
        env.close();

        auto const closed = env.app().getLedgerMaster().getClosedLedger();
        CountingView const view(*closed);
        env.app().getTxQ().processClosedLedger(env.app(), view, false);
        BEAST_EXPECT(view.withMeta == 0);
        BEAST_EXPECT(view.withoutMeta == 5);
        // Levels 256,000 .. 1,280,000; the median is the third.
        BEAST_EXPECT(
            env.app().getTxQ().getMetrics(*env.current()).medFeeLevel == FeeLevel64{768'000});

        // Ledger::forEachTx hands out the same transactions as txs, in the same order.
        std::vector<TxID> viaTxs;
        for (auto const& [tx, meta] : closed->txs)
        {
            BEAST_EXPECT(meta);
            viaTxs.push_back(tx->getTransactionID());
        }
        std::vector<TxID> viaForEach;
        closed->forEachTx(
            [&](STTx const& tx) { viaForEach.push_back(tx.getTransactionID()); }, nullptr);
        BEAST_EXPECT(viaTxs.size() == 5);
        BEAST_EXPECT(viaForEach == viaTxs);
    }

    void
    testParsedTxs()
    {
        testcase("fee metrics take the transactions already parsed");
        using namespace jtx;
        Env env(*this);
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(100'000), alice, bob);
        env.close();
        for (int i = 0; i < 5; ++i)
            env(pay(alice, bob, XRP(1)), Fee(10'000 * (i + 1)));
        env.close();
        auto const closed = env.app().getLedgerMaster().getClosedLedger();
        auto& txq = env.app().getTxQ();

        // The ledger's own transactions, parsed: the metrics match those from the ledger.
        ParsedTxs same;
        for (auto const& [tx, meta] : closed->txs)
            same.emplace(tx->getTransactionID(), tx);
        BEAST_EXPECT(same.size() == 5);
        txq.processClosedLedger(env.app(), *closed, false);
        auto const fromLedger = txq.getMetrics(*env.current());
        txq.processClosedLedger(env.app(), *closed, false, &same);
        auto const fromParsed = txq.getMetrics(*env.current());
        BEAST_EXPECT(fromParsed.medFeeLevel == fromLedger.medFeeLevel);
        BEAST_EXPECT(fromParsed.medFeeLevel == FeeLevel64{768'000});
        BEAST_EXPECT(fromParsed.txPerLedger == fromLedger.txPerLedger);
        BEAST_EXPECT(fromParsed.txCount == fromLedger.txCount);

        // A parsed transaction is taken in place of the ledger's under its ID: three of the five
        // stand in at a fee of 100,000, so the median level is 2,560,000.
        ParsedTxs standIns;
        std::size_t n = 0;
        for (auto const& [tx, meta] : closed->txs)
        {
            if (n++ == 3)
                break;
            auto const jt =
                env.jt(pay(alice, bob, XRP(1)), Fee(100'000), Seq(tx->getFieldU32(sfSequence)));
            standIns.emplace(tx->getTransactionID(), jt.stx);
        }
        BEAST_EXPECT(standIns.size() == 3);
        CountingView const view(*closed);
        txq.processClosedLedger(env.app(), view, false, &standIns);
        BEAST_EXPECT(view.withMeta == 0);
        BEAST_EXPECT(view.withoutMeta == 5);
        BEAST_EXPECT(txq.getMetrics(*env.current()).medFeeLevel == FeeLevel64{2'560'000});
    }

public:
    void
    run() override
    {
        testKnownAnswer();
        testUnparsableLeaf();
        testMetadataNotRead();
        testCountingView();
        testParsedTxs();
    }
};

BEAST_DEFINE_TESTSUITE(TxQFeeMetrics, app, xrpl);

}  // namespace xrpl::test
