#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/fee.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/tx/apply.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * A journal sink that keeps every line and hands each one to an optional callback.
 */
class OpenLedgerSink : public beast::Journal::Sink
{
    std::mutex mutex_;
    std::vector<std::string> lines_;

public:
    std::function<void(std::string const&)> onWrite;

    OpenLedgerSink() : beast::Journal::Sink(beast::Severity::Trace, false)
    {
    }

    void
    write(beast::Severity, std::string const& text) override
    {
        {
            std::scoped_lock const lock(mutex_);
            lines_.push_back(text);
        }
        if (onWrite)
            onWrite(text);
    }

    void
    writeAlways(beast::Severity level, std::string const& text) override
    {
        write(level, text);
    }

    std::vector<std::string>
    lines()
    {
        std::scoped_lock const lock(mutex_);
        return lines_;
    }
};

class OpenLedger_test : public beast::unit_test::Suite
{
    using Fields = std::map<std::string, std::string>;
    using TxPtr = std::shared_ptr<STTx const>;

    // An OpenLedger of its own on top of an Env's last closed ledger, logging to test sinks.
    struct Fixture
    {
        jtx::Env env;
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        jtx::Account const carol{"carol"};
        jtx::Account const dave{"dave"};
        OpenLedgerSink sink;
        OpenLedgerSink perfSink;
        std::shared_ptr<Ledger const> base;
        std::unique_ptr<OpenLedger> ol;

        explicit Fixture(beast::unit_test::Suite& suite) : env(suite)
        {
            env.fund(jtx::XRP(10'000), alice, bob, carol, dave);
            env.close();
            base = env.app().getLedgerMaster().getClosedLedger();
            ol = std::make_unique<OpenLedger>(
                base, env.app().getCachedSLEs(), beast::Journal(sink), beast::Journal(perfSink));
        }

        // A signed payment of `drops` from `from` to `to` with sequence `seq`.
        TxPtr
        payment(jtx::Account const& from, jtx::Account const& to, std::uint32_t seq, int drops)
        {
            return env.jt(jtx::pay(from, to, jtx::drops(drops)), jtx::Seq(seq), jtx::Fee(10)).stx;
        }

        // The next sequence of `account` in `view`.
        static std::uint32_t
        seqIn(ReadView const& view, jtx::Account const& account)
        {
            return view.read(keylet::account(account.id()))->at(sfSequence);
        }

        // Apply `tx` to the open ledger through modify(); true when it applied.
        bool
        submit(TxPtr const& tx)
        {
            bool applied = false;
            ol->modify([&](OpenView& view, beast::Journal j) {
                applied = xrpl::apply(env.app(), view, *tx, TapNone, j).applied;
                return applied;
            });
            return applied;
        }

        // A closed ledger on `parent` built from `txs`.
        std::shared_ptr<Ledger const>
        build(std::shared_ptr<Ledger const> const& parent, std::vector<TxPtr> const& txs)
        {
            CanonicalTXSet set(parent->header().hash);
            for (auto const& tx : txs)
                set.insert(tx);
            std::set<TxID> failed;
            auto const& header = parent->header();
            return buildLedger(
                parent,
                header.closeTime + header.closeTimeResolution,
                true,
                header.closeTimeResolution,
                env.app(),
                set,
                failed,
                env.journal);
        }

        // accept() with no modifier.
        void
        accept(
            std::shared_ptr<Ledger const> const& built,
            OrderedTxs const& locals,
            bool retriesFirst,
            OrderedTxs& retries)
        {
            ol->accept(
                env.app(), built->rules(), built, locals, retriesFirst, retries, TapNone, "test");
        }

        // Field maps of every Perf line whose first token is `event`.
        std::vector<Fields>
        events(std::string const& event)
        {
            std::vector<Fields> out;
            for (auto const& line : perfSink.lines())
            {
                std::istringstream in(line);
                std::string token;
                if (!(in >> token) || token != event)
                    continue;
                Fields f;
                while (in >> token)
                {
                    auto const eq = token.find('=');
                    if (eq != std::string::npos)
                        f[token.substr(0, eq)] = token.substr(eq + 1);
                }
                out.push_back(std::move(f));
            }
            return out;
        }

        // The single openaccept line, or an empty map.
        Fields
        openAccept()
        {
            auto const lines = events("openaccept");
            return lines.size() == 1 ? lines.front() : Fields{};
        }
    };

    static std::string
    field(Fields const& f, std::string const& key)
    {
        auto const it = f.find(key);
        return it == f.end() ? std::string{} : it->second;
    }

    void
    testSkippedNotDeserialized()
    {
        testcase("open transactions already in the closed ledger are not deserialized");
        Fixture fx(*this);
        auto const& base = *fx.base;
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t2) && fx.submit(t3));

        auto const built = fx.build(fx.base, {t1, t2});
        BEAST_EXPECT(built->txExists(t1->getTransactionID()));
        BEAST_EXPECT(built->txExists(t2->getTransactionID()));

        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        fx.accept(built, locals, false, retries);

        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "txs") == "3");
        BEAST_EXPECT(field(f, "skipped") == "2");
        BEAST_EXPECT(field(f, "reapplied") == "1");
        BEAST_EXPECT(field(f, "deserialized") == "1");

        auto const open = fx.ol->current();
        BEAST_EXPECT(open->header().seq == built->header().seq + 1);
        BEAST_EXPECT(open->txCount() == 1);
        BEAST_EXPECT(open->txExists(t3->getTransactionID()));
    }

    void
    testLocalsSkipped()
    {
        testcase("local transactions in the closed ledger or the new open view are not reapplied");
        Fixture fx(*this);
        auto const& base = *fx.base;
        // t1: open and closed. t2: closed only. t3: open only. t4: local only.
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        auto const t4 = fx.payment(fx.bob, fx.alice, Fixture::seqIn(base, fx.bob), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t3));

        auto const built = fx.build(fx.base, {t1, t2});
        BEAST_EXPECT(built->txExists(t2->getTransactionID()));

        OrderedTxs locals(uint256{});
        for (auto const& tx : {t1, t2, t3, t4})
            locals.insert(tx);
        OrderedTxs retries(uint256{});
        fx.accept(built, locals, false, retries);

        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "locals_skipped") == "3");
        BEAST_EXPECT(field(f, "locals_applied") == "1");

        auto const open = fx.ol->current();
        BEAST_EXPECT(open->txCount() == 2);
        BEAST_EXPECT(open->txExists(t3->getTransactionID()));
        BEAST_EXPECT(open->txExists(t4->getTransactionID()));
    }

    void
    testRelayAfterSwap()
    {
        testcase("relay runs on the published open view and skips relayed transactions");
        Fixture fx(*this);
        auto const& base = *fx.base;
        // t1: open and closed. t3 and t5: open only; t5 already relayed.
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        auto const t5 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t3) && fx.submit(t5));
        BEAST_EXPECT(fx.env.app().getHashRouter().shouldRelay(t5->getTransactionID()));

        auto const built = fx.build(fx.base, {t1});

        // The sequence of the published open view each time a transaction is relayed.
        std::vector<LedgerIndex> relayedFrom;
        fx.sink.onWrite = [&](std::string const& text) {
            if (text.starts_with("Relaying recovered tx"))
                relayedFrom.push_back(fx.ol->current()->header().seq);
        };
        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        fx.accept(built, locals, false, retries);
        fx.sink.onWrite = nullptr;

        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "relayed") == "1");
        BEAST_EXPECT(field(f, "relay_deserialized") == "1");
        BEAST_EXPECT(relayedFrom == std::vector<LedgerIndex>{built->header().seq + 1});
        BEAST_EXPECT(fx.ol->current()->txCount() == 2);
        BEAST_EXPECT(!fx.env.app().getHashRouter().shouldRelay(t3->getTransactionID()));
    }

public:
    void
    run() override
    {
        testSkippedNotDeserialized();
        testLocalsSkipped();
        testRelayAfterSwap();
    }
};

BEAST_DEFINE_TESTSUITE(OpenLedger, app, xrpl);

}  // namespace xrpl::test
