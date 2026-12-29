#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/batch.h>
#include <test/jtx/fee.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/misc/TxQ.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/tx/apply.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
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
        payment(
            jtx::Account const& from,
            jtx::Account const& to,
            std::uint32_t seq,
            std::int64_t drops)
        {
            return env.jt(jtx::pay(from, to, jtx::drops(drops)), jtx::Seq(seq), jtx::Fee(10)).stx;
        }

        // The next sequence of `account` in `view`.
        static std::uint32_t
        seqIn(ReadView const& view, jtx::Account const& account)
        {
            return view.read(keylet::account(account.id()))->at(sfSequence);
        }

        // Apply `tx` to `open` through modify(); true when it applied.
        static bool
        submitTo(Application& app, OpenLedger& open, TxPtr const& tx)
        {
            bool applied = false;
            open.modify([&](OpenView& view, beast::Journal j) {
                applied = xrpl::apply(app, view, *tx, TapNone, j).applied;
                return applied;
            });
            return applied;
        }

        // Apply `tx` to the open ledger through modify(); true when it applied.
        bool
        submit(TxPtr const& tx)
        {
            return submitTo(env.app(), *ol, tx);
        }

        // An OpenLedger of its own on `ledger`, logging to the fixture's sinks.
        std::unique_ptr<OpenLedger>
        openOn(std::shared_ptr<Ledger const> const& ledger)
        {
            return std::make_unique<OpenLedger>(
                ledger, env.app().getCachedSLEs(), beast::Journal(sink), beast::Journal(perfSink));
        }

        // Turn `[parallel_apply]` on with four workers, or off.
        void
        parallel(bool enable)
        {
            env.app().config().parallelApplyEnabled = enable;
            env.app().config().parallelApplyWorkers = 4;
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

    void
    testRelayCarriesFirstSeen()
    {
        testcase("relay sends a recovered transaction with its first-seen time from a job");
        using namespace std::chrono_literals;
        Fixture fx(*this);
        auto const& base = *fx.base;
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);

        // Insert t3 with a first-seen time long before its insert.
        auto const t0 = std::chrono::system_clock::now() - 1h;
        fx.ol->modify([&](OpenView& view, beast::Journal j) {
            auto const applied = xrpl::apply(fx.env.app(), view, *t3, TapNone, j).applied;
            view.keepTxSeen(t3->getTransactionID(), t0);
            return applied;
        });

        auto const peer = makeCapturePeer<ThreadPeer>(fx.env);
        auto const built = fx.build(fx.base, {});
        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        fx.accept(built, locals, false, retries);
        fx.env.app().getJobQueue().rendezvous();

        auto const sent = peer->sentTransactions();
        BEAST_EXPECT(sent.size() == 1);
        if (!sent.empty())
        {
            BEAST_EXPECT(sent.front().firstseen() == txSeenMs(t0));
            BEAST_EXPECT(!sent.front().deferred());
        }
        // The TxRelay job sends, not the thread that accepted.
        auto const self = std::this_thread::get_id();
        BEAST_EXPECT(peer->threads().size() == 1);
        BEAST_EXPECT(
            std::ranges::none_of(peer->threads(), [self](std::thread::id t) { return t == self; }));
    }

    void
    testSubmitDuringAccept()
    {
        testcase("a transaction submitted while accept applies the snapshot lands once");
        Fixture fx(*this);
        auto const& base = *fx.base;
        // t1: open and closed. t3: open only. t2: closed, submitted during accept. t4: submitted
        // during accept.
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        auto const t4 = fx.payment(fx.bob, fx.alice, Fixture::seqIn(base, fx.bob), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t3));

        auto const built = fx.build(fx.base, {t1, t2});

        bool fired = false;
        bool submitted = false;
        fx.sink.onWrite = [&](std::string const& text) {
            if (fired || !text.starts_with("accept snapshot"))
                return;
            fired = true;
            submitted = fx.submit(t2) && fx.submit(t4);
        };
        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        fx.accept(built, locals, false, retries);
        fx.sink.onWrite = nullptr;
        BEAST_EXPECT(fired && submitted);

        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "txs") == "4");
        BEAST_EXPECT(field(f, "snap_txs") == "2");
        BEAST_EXPECT(field(f, "delta_txs") == "2");
        BEAST_EXPECT(field(f, "skipped") == "2");
        BEAST_EXPECT(field(f, "reapplied") == "2");

        auto const open = fx.ol->current();
        BEAST_EXPECT(open->header().seq == built->header().seq + 1);
        BEAST_EXPECT(open->txCount() == 2);
        BEAST_EXPECT(open->txExists(t3->getTransactionID()));
        BEAST_EXPECT(open->txExists(t4->getTransactionID()));
        BEAST_EXPECT(!open->txExists(t2->getTransactionID()));
    }

    // OpenLedger's apply outcome: 0 applied or queued, 1 failed, 2 retriable.
    static int
    referenceApplyOne(Application& app, OpenView& view, STTx const& tx, bool retry)
    {
        auto const result = xrpl::apply(
            app,
            view,
            tx,
            retry ? TapRetry : TapNone,
            beast::Journal{beast::Journal::getNullSink()});
        if (result.applied || result.ter == terQUEUED)
            return 0;
        if (isTefFailure(result.ter) || isTemMalformed(result.ter) || isTelLocal(result.ter))
            return 1;
        return 2;
    }

    // OpenLedger's retry passes.
    static void
    referenceRetries(Application& app, OpenView& view, OrderedTxs& retries)
    {
        bool retry = true;
        for (int pass = 0; pass < LEDGER_TOTAL_PASSES; ++pass)
        {
            int changes = 0;
            auto iter = retries.begin();
            while (iter != retries.end())
            {
                auto const outcome = referenceApplyOne(app, view, *iter->second, retry);
                if (outcome == 0)
                    ++changes;
                if (outcome == 2)
                {
                    ++iter;
                }
                else
                {
                    iter = retries.erase(iter);
                }
            }
            if (changes == 0 && !retry)
                return;
            if (changes == 0 || (pass >= LEDGER_RETRY_PASSES))
                retry = false;
        }
    }

    // The open view accept() built before it applied a snapshot outside its lock: every
    // transaction of the open view at the lock, in key order, under the lock.
    static std::shared_ptr<OpenView>
    referenceAccept(
        Application& app,
        std::shared_ptr<Ledger const> const& built,
        OpenView const& atLock,
        OrderedTxs const& locals,
        bool retriesFirst,
        OrderedTxs& retries)
    {
        auto view = std::make_shared<OpenView>(kOpenLedger, built->rules(), built);
        if (retriesFirst)
            referenceRetries(app, *view, retries);
        if (!atLock.txs.empty())
        {
            for (auto const& [tx, meta] : atLock.txs)
            {
                (void)meta;
                if (built->txExists(tx->getTransactionID()))
                    continue;
                if (referenceApplyOne(app, *view, *tx, true) == 2)
                    retries.insert(tx);
            }
            referenceRetries(app, *view, retries);
        }
        for (auto const& [key, tx] : locals)
        {
            (void)key;
            app.getTxQ().apply(
                app, *view, tx, TapNone, beast::Journal{beast::Journal::getNullSink()});
        }
        return view;
    }

    static std::set<uint256>
    keysOf(OpenView const& view)
    {
        std::set<uint256> keys;
        view.visitTxs([&](uint256 const& key, Slice, TxSeenTime) { keys.insert(key); });
        return keys;
    }

    static std::set<uint256>
    keysOf(OrderedTxs const& txs)
    {
        std::set<uint256> keys;
        for (auto const& [key, tx] : txs)
        {
            (void)key;
            keys.insert(tx->getTransactionID());
        }
        return keys;
    }

    void
    testRandomizedEquivalence()
    {
        testcase("the open view equals the one built wholly under the lock, randomized");
        Fixture fx(*this);
        auto& app = fx.env.app();
        beast::XorShiftEngine rng(20'261'023);
        std::vector<jtx::Account const*> const accounts{&fx.alice, &fx.bob, &fx.carol, &fx.dave};
        auto const pick = [&](std::size_t n) {
            return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng);
        };
        auto const chance = [&](std::size_t percent) { return pick(100) < percent; };
        auto const byId = [&](AccountID const& id) -> jtx::Account const& {
            for (auto const* a : accounts)
            {
                if (a->id() == id)
                    return *a;
            }
            return *accounts.front();
        };
        // A payment between two random accounts with sequence `seqOf(from) + gap`; one in
        // ten cannot be funded.
        auto const randomPayment = [&](auto const& seqOf, std::uint32_t gap) {
            auto const i = pick(accounts.size());
            auto const j = (i + 1 + pick(accounts.size() - 1)) % accounts.size();
            std::int64_t const drops =
                chance(10) ? 20'000'000'000 : static_cast<std::int64_t>(1 + pick(1'000'000));
            return fx.payment(*accounts[i], *accounts[j], seqOf(*accounts[i]) + gap, drops);
        };
        auto const openSeq = [&](jtx::Account const& a) {
            return Fixture::seqIn(*fx.ol->current(), a);
        };

        std::size_t constexpr rounds = 16;
        std::size_t fired = 0;
        // Work over all rounds, so the comparison is known to cover each path.
        std::size_t reapplied = 0;
        std::size_t delta = 0;
        std::size_t localsSkipped = 0;
        std::size_t carried = 0;
        auto const count = [](Fields const& f, std::string const& key) -> std::size_t {
            auto const value = field(f, key);
            return value.empty() ? 0 : std::stoul(value);
        };
        auto parent = fx.base;
        for (std::size_t round = 0; round < rounds; ++round)
        {
            auto const n = 4 + pick(16);
            for (std::size_t i = 0; i < n; ++i)
                fx.submit(randomPayment(openSeq, 0));

            std::vector<TxPtr> open;
            for (auto const& [tx, meta] : fx.ol->current()->txs)
            {
                (void)meta;
                open.push_back(tx);
            }

            std::vector<TxPtr> closed;
            for (auto const& tx : open)
            {
                if (chance(70))
                    closed.push_back(tx);
            }
            if (!open.empty() && chance(50))
            {
                // Same account and sequence as an open transaction, only in the closed ledger.
                auto const& tx = *open[pick(open.size())];
                auto const& from = byId(tx[sfAccount]);
                auto const& to = &from == &fx.alice ? fx.bob : fx.alice;
                closed.push_back(fx.payment(from, to, tx.getSeqProxy().value(), 777));
            }
            auto const built = fx.build(parent, closed);

            bool const retriesFirst = chance(50);
            OrderedTxs retries(uint256{});
            if (chance(50))
                retries.insert(randomPayment(openSeq, 1));
            if (chance(50))
                retries.insert(randomPayment(openSeq, 0));

            OrderedTxs locals(uint256{});
            for (auto const& tx : open)
            {
                if (chance(30))
                    locals.insert(tx);
            }
            for (auto const& tx : closed)
            {
                if (chance(20))
                    locals.insert(tx);
            }
            if (chance(50))
                locals.insert(randomPayment(openSeq, 0));

            auto const before = fx.ol->current();
            std::shared_ptr<OpenView const> atLock;
            bool inHook = false;
            fx.sink.onWrite = [&](std::string const& text) {
                if (inHook || atLock || !text.starts_with("accept snapshot"))
                    return;
                inHook = true;
                auto const m = 1 + pick(4);
                for (std::size_t i = 0; i < m; ++i)
                    fx.submit(randomPayment(openSeq, 0));
                atLock = fx.ol->current();
                inHook = false;
            };
            OrderedTxs refRetries = retries;
            fx.accept(built, locals, retriesFirst, retries);
            fx.sink.onWrite = nullptr;
            if (atLock)
            {
                ++fired;
            }
            else
            {
                atLock = before;
            }

            auto const reference =
                referenceAccept(app, built, *atLock, locals, retriesFirst, refRetries);
            auto const now = fx.ol->current();
            BEAST_EXPECT(now->header().seq == built->header().seq + 1);
            BEAST_EXPECTS(keysOf(*now) == keysOf(*reference), "round " + std::to_string(round));
            BEAST_EXPECTS(keysOf(retries) == keysOf(refRetries), "round " + std::to_string(round));
            auto const lines = fx.events("openaccept");
            if (BEAST_EXPECT(lines.size() == round + 1))
            {
                reapplied += count(lines.back(), "reapplied");
                delta += count(lines.back(), "delta_txs");
                localsSkipped += count(lines.back(), "locals_skipped");
            }
            carried += now->txCount();
            parent = built;
        }
        BEAST_EXPECT(fired == rounds);
        BEAST_EXPECT(reapplied > 0);
        BEAST_EXPECT(delta > 0);
        BEAST_EXPECT(localsSkipped > 0);
        BEAST_EXPECT(carried > 0);
    }

    void
    testSeenKeptOverAccept()
    {
        testcase("accept keeps the first-seen time of every open transaction it applies again");
        using namespace std::chrono_literals;
        Fixture fx(*this);
        auto const aliceSeq = Fixture::seqIn(*fx.ol->current(), fx.alice);
        // Two payments from alice whose later sequence sorts first, so accept applies it on a
        // retry pass.
        TxPtr low;
        TxPtr high;
        for (std::int64_t drops = 1;; ++drops)
        {
            low = fx.payment(fx.alice, fx.bob, aliceSeq, drops);
            high = fx.payment(fx.alice, fx.bob, aliceSeq + 1, drops);
            if (high->getTransactionID() < low->getTransactionID())
                break;
        }
        auto const other =
            fx.payment(fx.carol, fx.dave, Fixture::seqIn(*fx.ol->current(), fx.carol), 1);
        BEAST_EXPECT(fx.submit(low));
        BEAST_EXPECT(fx.submit(high));
        BEAST_EXPECT(fx.submit(other));

        auto const t0 = std::chrono::system_clock::now() - 60s;
        fx.ol->modify([&](OpenView& view, beast::Journal) {
            view.keepTxSeen(low->getTransactionID(), t0);
            view.keepTxSeen(high->getTransactionID(), t0 + 1s);
            view.keepTxSeen(other->getTransactionID(), t0 + 2s);
            return true;
        });

        // Consensus hands `other` back as a disputed transaction, applied first.
        auto const built = fx.build(fx.base, {});
        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        retries.insert(other);
        fx.accept(built, locals, true, retries);

        auto const next = fx.ol->current();
        BEAST_EXPECT(next->txCount() == 3);
        BEAST_EXPECT(next->txSeen(low->getTransactionID()) == t0);
        BEAST_EXPECT(next->txSeen(high->getTransactionID()) == t0 + 1s);
        BEAST_EXPECT(next->txSeen(other->getTransactionID()) == t0 + 2s);
    }

    void
    testSeenFromTransaction()
    {
        testcase("the batch records the first-seen time of the Transaction it applies");
        using namespace std::chrono_literals;
        jtx::Env env(*this);
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        env.fund(jtx::XRP(10'000), alice, bob);
        env.close();

        auto const stx = env.jt(jtx::pay(alice, bob, jtx::XRP(1))).stx;
        std::string reason;
        auto tx = std::make_shared<Transaction>(stx, reason, env.app());
        auto const t0 = std::chrono::system_clock::now() - 5s;
        tx->setFirstSeen(t0);
        env.app().getOPs().processTransaction(tx, true, true, NetworkOPs::FailHard::No);
        BEAST_EXPECT(env.current()->txSeen(stx->getTransactionID()) == t0);
    }

    void
    testScheduledMatchesSerial()
    {
        testcase("the scheduled snapshot rebuild equals the serial one");
        Fixture fx(*this);
        auto& env = fx.env;
        // 100 sender and receiver pairs, each sender with a chain of 20 payments.
        std::size_t constexpr pairs = 100;
        std::uint32_t constexpr chain = 20;
        std::vector<jtx::Account> senders;
        std::vector<jtx::Account> receivers;
        for (std::size_t i = 0; i < pairs; ++i)
        {
            senders.emplace_back("s" + std::to_string(i));
            receivers.emplace_back("r" + std::to_string(i));
            env.fund(jtx::XRP(10'000), senders.back(), receivers.back());
            if (i % 25 == 24)
                env.close();
        }
        // `poor` can pay `sink` only after `funder` pays it.
        jtx::Account const funder{"funder"};
        jtx::Account const poor{"poor"};
        jtx::Account const sink{"sink"};
        env.fund(jtx::XRP(10'000), funder, sink);
        env.fund(jtx::XRP(1'000), poor);
        env.close();
        auto const base = env.app().getLedgerMaster().getClosedLedger();

        std::vector<TxPtr> open;
        std::vector<TxPtr> closed;
        for (std::size_t i = 0; i < pairs; ++i)
        {
            auto const first = Fixture::seqIn(*base, senders[i]);
            for (std::uint32_t k = 0; k < chain; ++k)
            {
                open.push_back(fx.payment(senders[i], receivers[i], first + k, 1'000 + k));
                if (k < chain / 3)
                    closed.push_back(open.back());
            }
        }
        open.push_back(fx.payment(funder, poor, Fixture::seqIn(*base, funder), 5'000'000'000));
        open.push_back(fx.payment(poor, sink, Fixture::seqIn(*base, poor), 4'000'000'000));

        auto const serial = fx.openOn(base);
        auto const scheduled = fx.openOn(base);
        std::size_t submitted = 0;
        for (auto const& tx : open)
        {
            if (Fixture::submitTo(env.app(), *serial, tx) &&
                Fixture::submitTo(env.app(), *scheduled, tx))
                ++submitted;
        }
        BEAST_EXPECT(submitted == open.size());
        auto const built = fx.build(base, closed);
        BEAST_EXPECT(std::ranges::all_of(closed, [&](TxPtr const& tx) {
            return built->txExists(tx->getTransactionID());
        }));

        OrderedTxs const locals(uint256{});
        OrderedTxs serialRetries(uint256{});
        OrderedTxs scheduledRetries(uint256{});
        fx.parallel(false);
        serial->accept(
            env.app(), built->rules(), built, locals, false, serialRetries, TapNone, "test");
        fx.parallel(true);
        scheduled->accept(
            env.app(), built->rules(), built, locals, false, scheduledRetries, TapNone, "test");
        fx.parallel(false);

        auto const lines = fx.events("openaccept");
        if (BEAST_EXPECT(lines.size() == 2))
        {
            BEAST_EXPECT(field(lines[0], "parallel") == "0");
            BEAST_EXPECT(field(lines[1], "parallel") == "1");
            auto const groups = field(lines[1], "groups");
            BEAST_EXPECTS(!groups.empty() && std::stoul(groups) > 1, "groups=" + groups);
            BEAST_EXPECT(field(lines[1], "skipped") == std::to_string(closed.size()));
        }

        auto const serialView = serial->current();
        auto const scheduledView = scheduled->current();
        BEAST_EXPECT(serialView->txCount() > 0);
        BEAST_EXPECT(keysOf(*serialView) == keysOf(*scheduledView));
        BEAST_EXPECT(keysOf(serialRetries) == keysOf(scheduledRetries));
        BEAST_EXPECT(scheduledView->txExists(open.back()->getTransactionID()));
        std::vector<jtx::Account const*> accounts{&funder, &poor, &sink};
        for (std::size_t i = 0; i < pairs; ++i)
        {
            accounts.push_back(&senders[i]);
            accounts.push_back(&receivers[i]);
        }
        std::size_t same = 0;
        for (auto const* account : accounts)
        {
            auto const a = serialView->read(keylet::account(account->id()));
            auto const b = scheduledView->read(keylet::account(account->id()));
            if (a && b && a->at(sfBalance) == b->at(sfBalance) &&
                a->at(sfSequence) == b->at(sfSequence))
                ++same;
        }
        BEAST_EXPECT(same == accounts.size());
    }

    void
    testModifyBetweenPrepareAndAccept()
    {
        testcase("a transaction submitted between prepare and accept lands in the new view");
        Fixture fx(*this);
        auto& app = fx.env.app();
        auto const& base = *fx.base;
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        auto const t4 = fx.payment(fx.bob, fx.alice, Fixture::seqIn(base, fx.bob), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t2) && fx.submit(t3));
        auto const built = fx.build(fx.base, {t1});

        OrderedTxs const retries(uint256{});
        auto prepared = fx.ol->prepare(app, built->rules(), built, false, retries, TapNone);
        BEAST_EXPECT(fx.submit(t4));
        OrderedTxs const locals(uint256{});
        fx.ol->accept(app, prepared, locals, TapNone, "test");

        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "snap_txs") == "3");
        BEAST_EXPECT(field(f, "delta_txs") == "1");
        BEAST_EXPECT(field(f, "fallback") == "0");
        BEAST_EXPECT(!field(f, "prepare_us").empty());
        auto const open = fx.ol->current();
        BEAST_EXPECT(open->header().seq == built->header().seq + 1);
        BEAST_EXPECT(
            keysOf(*open) ==
            std::set<uint256>(
                {t2->getTransactionID(), t3->getTransactionID(), t4->getTransactionID()}));
    }

    void
    testAcceptBetweenFallsBack()
    {
        testcase("an accept between prepare and accept makes the rebuild serial");
        Fixture fx(*this);
        auto& app = fx.env.app();
        auto const& base = *fx.base;
        auto const t1 = fx.payment(fx.alice, fx.bob, Fixture::seqIn(base, fx.alice), 1'000);
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        // A disputed transaction, applied first.
        auto const r = fx.payment(fx.bob, fx.alice, Fixture::seqIn(base, fx.bob), 1'000);
        BEAST_EXPECT(fx.submit(t1) && fx.submit(t2) && fx.submit(t3));
        auto const built = fx.build(fx.base, {t1});
        auto const other = fx.build(fx.base, {t1, t2});

        OrderedTxs input(uint256{});
        input.insert(r);
        auto prepared = fx.ol->prepare(app, built->rules(), built, true, input, TapNone);
        OrderedTxs const locals(uint256{});
        OrderedTxs otherRetries(uint256{});
        fx.accept(other, locals, false, otherRetries);
        auto const atLock = fx.ol->current();
        fx.ol->accept(app, prepared, locals, TapNone, "test");

        OrderedTxs refRetries = input;
        auto const reference = referenceAccept(app, built, *atLock, locals, true, refRetries);
        auto const lines = fx.events("openaccept");
        if (BEAST_EXPECT(lines.size() == 2))
        {
            BEAST_EXPECT(field(lines[0], "fallback") == "0");
            BEAST_EXPECT(field(lines[1], "fallback") == "1");
        }
        auto const open = fx.ol->current();
        BEAST_EXPECT(open->header().seq == built->header().seq + 1);
        BEAST_EXPECT(keysOf(*open) == keysOf(*reference));
        BEAST_EXPECT(keysOf(prepared.retries) == keysOf(refRetries));
        BEAST_EXPECT(open->txExists(r->getTransactionID()));
        BEAST_EXPECT(open->txExists(t3->getTransactionID()));
    }

    void
    testBatchSnapshotSerial()
    {
        testcase("a snapshot holding a Batch is rebuilt serially");
        Fixture fx(*this);
        auto& app = fx.env.app();
        auto const& base = *fx.base;
        auto const seq = Fixture::seqIn(base, fx.alice);
        auto const batchTx =
            fx.env
                .jt(jtx::batch::outer(
                        fx.alice, seq, jtx::batch::calcBatchFee(fx.env, 0, 2), tfAllOrNothing),
                    jtx::batch::Inner(jtx::pay(fx.alice, fx.bob, jtx::XRP(1)), seq + 1),
                    jtx::batch::Inner(jtx::pay(fx.alice, fx.bob, jtx::XRP(1)), seq + 2))
                .stx;
        auto const t2 = fx.payment(fx.carol, fx.bob, Fixture::seqIn(base, fx.carol), 1'000);
        auto const t3 = fx.payment(fx.dave, fx.bob, Fixture::seqIn(base, fx.dave), 1'000);
        BEAST_EXPECT(fx.submit(batchTx) && fx.submit(t2) && fx.submit(t3));
        auto const before = fx.ol->current();
        auto const built = fx.build(fx.base, {});

        OrderedTxs const locals(uint256{});
        OrderedTxs retries(uint256{});
        fx.parallel(true);
        fx.accept(built, locals, false, retries);
        fx.parallel(false);

        OrderedTxs refRetries(uint256{});
        auto const reference = referenceAccept(app, built, *before, locals, false, refRetries);
        auto const f = fx.openAccept();
        BEAST_EXPECT(field(f, "parallel") == "0");
        BEAST_EXPECT(field(f, "groups") == "0");
        auto const open = fx.ol->current();
        // The Batch, its two inner transactions, t2 and t3.
        BEAST_EXPECTS(open->txCount() == 5, std::to_string(open->txCount()));
        BEAST_EXPECT(open->txExists(batchTx->getTransactionID()));
        BEAST_EXPECT(keysOf(*open) == keysOf(*reference));
    }

public:
    void
    run() override
    {
        testSkippedNotDeserialized();
        testLocalsSkipped();
        testRelayAfterSwap();
        testRelayCarriesFirstSeen();
        testSubmitDuringAccept();
        testRandomizedEquivalence();
        testSeenKeptOverAccept();
        testSeenFromTransaction();
        testScheduledMatchesSerial();
        testModifyBetweenPrepareAndAccept();
        testAcceptBetweenFallsBack();
        testBatchSnapshotSerial();
    }
};

BEAST_DEFINE_TESTSUITE(OpenLedger, app, xrpl);

}  // namespace xrpl::test
