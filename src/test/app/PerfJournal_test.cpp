#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/jtx/ter.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/misc/TxQ.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/TxBatchStore.h>
#include <xrpld/overlay/TxBatches.h>
#include <xrpld/overlay/detail/Handshake.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>

#include <boost/algorithm/string/predicate.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * Logs that keep every line written to the "Perf" partition and drop the rest.
 */
class PerfLines : public Logs
{
public:
    struct Store
    {
        std::mutex mutex;
        std::vector<std::string> lines;
    };

private:
    std::shared_ptr<Store> store_;

    class PerfSink : public beast::Journal::Sink
    {
        std::shared_ptr<Store> store_;

    public:
        PerfSink(beast::Severity threshold, std::shared_ptr<Store> store)
            : beast::Journal::Sink(threshold, false), store_(std::move(store))
        {
        }

        void
        write(beast::Severity, std::string const& text) override
        {
            std::scoped_lock const lock(store_->mutex);
            store_->lines.push_back(text);
        }

        void
        writeAlways(beast::Severity level, std::string const& text) override
        {
            write(level, text);
        }
    };

    class NullSink : public beast::Journal::Sink
    {
    public:
        explicit NullSink(beast::Severity threshold) : beast::Journal::Sink(threshold, false)
        {
        }

        void
        write(beast::Severity, std::string const&) override
        {
        }

        void
        writeAlways(beast::Severity, std::string const&) override
        {
        }
    };

public:
    explicit PerfLines(std::shared_ptr<Store> store)
        : Logs(beast::Severity::Error), store_(std::move(store))
    {
    }

    std::unique_ptr<beast::Journal::Sink>
    makeSink(std::string const& partition, beast::Severity threshold) override
    {
        if (boost::iequals(partition, "Perf"))
            return std::make_unique<PerfSink>(threshold, store_);
        return std::make_unique<NullSink>(threshold);
    }
};

class PerfJournal_test : public beast::unit_test::Suite
{
    using Fields = std::map<std::string, std::string>;

    std::shared_ptr<PerfLines::Store> store_;

    // An Env on `cfg` whose [rpc_startup] turns the Perf partition up to info.
    std::unique_ptr<jtx::Env>
    makeEnv(std::unique_ptr<Config> cfg = jtx::envconfig())
    {
        store_ = std::make_shared<PerfLines::Store>();
        cfg->section(Sections::kRpcStartup)
            .append(R"({ "command": "log_level", "partition": "Perf", "severity": "info" })");
        return std::make_unique<jtx::Env>(
            *this, std::move(cfg), std::make_unique<PerfLines>(store_));
    }

    void
    clearLines()
    {
        std::scoped_lock const lock(store_->mutex);
        store_->lines.clear();
    }

    // Field maps of every captured line whose first token is `event`.
    std::vector<Fields>
    events(std::string const& event)
    {
        std::vector<std::string> lines;
        {
            std::scoped_lock const lock(store_->mutex);
            lines = store_->lines;
        }
        std::vector<Fields> out;
        for (auto const& line : lines)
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

    // True when every key is present with an unsigned decimal value.
    static bool
    hasCounts(Fields const& f, std::vector<std::string> const& keys)
    {
        return std::ranges::all_of(keys, [&](std::string const& k) {
            auto const it = f.find(k);
            return it != f.end() && !it->second.empty() &&
                std::ranges::all_of(it->second, [](char c) { return c >= '0' && c <= '9'; });
        });
    }

    // The txbatch post loop's parts are present and, each timed inside it, fit in post_us.
    void
    expectPostParts(Fields const& f)
    {
        std::vector<std::string> const parts{
            "post_head_us",
            "pub_us",
            "pop_wait_us",
            "pop_us",
            "batchlock_us",
            "relay_us",
            "state_us"};
        if (!BEAST_EXPECT(hasCounts(f, parts)) || !BEAST_EXPECT(hasCounts(f, {"post_us"})))
            return;
        std::uint64_t sum = 0;
        for (auto const& k : parts)
            sum += std::stoull(f.at(k));
        BEAST_EXPECT(sum <= std::stoull(f.at("post_us")));
    }

    // A thread CPU time is present and, a thread never running longer than the wall clock, fits in
    // its wall time within the clock granularity.
    void
    expectCpuFits(Fields const& f, std::string const& cpu, std::string const& wall)
    {
        constexpr std::uint64_t slack = 200;
        if (!BEAST_EXPECT(hasCounts(f, {cpu, wall})))
            return;
        BEAST_EXPECTS(std::stoull(f.at(cpu)) <= std::stoull(f.at(wall)) + slack, cpu);
    }

    // The txbatch line's result and origin counts: each listed key as given, every other 0; the
    // result classes partition n and modify_fail_us fits in modify_us.
    void
    expectBatchCounts(Fields const& f, std::map<std::string, std::uint64_t> const& expected)
    {
        std::vector<std::string> const results{
            "res_ok", "res_queued", "res_preseq", "res_pastseq", "res_tel", "res_other"};
        std::vector<std::string> const origins{"local", "relayed", "deferred_in"};
        if (!BEAST_EXPECT(hasCounts(f, results)) || !BEAST_EXPECT(hasCounts(f, origins)) ||
            !BEAST_EXPECT(hasCounts(f, {"n", "applied", "modify_us", "modify_fail_us"})))
            return;
        auto const n = [&f](std::string const& k) { return std::stoull(f.at(k)); };
        std::uint64_t sum = 0;
        for (auto const& k : results)
            sum += n(k);
        BEAST_EXPECT(sum == n("n"));
        BEAST_EXPECT(n("res_ok") == n("applied"));
        BEAST_EXPECT(n("local") + n("relayed") <= n("n"));
        BEAST_EXPECT(n("deferred_in") <= n("relayed"));
        BEAST_EXPECT(n("modify_fail_us") <= n("modify_us"));
        if (n("applied") == n("n"))
            BEAST_EXPECT(n("modify_fail_us") == 0);
        for (auto const& keys : {results, origins})
        {
            for (auto const& k : keys)
            {
                auto const it = expected.find(k);
                BEAST_EXPECTS(n(k) == (it == expected.end() ? 0 : it->second), k);
            }
        }
    }

    void
    testThreadCpuClock()
    {
        testcase("thread CPU clock");
        auto const start = perf::threadCpuNow();
        auto const wallStart = std::chrono::steady_clock::now();
        // Spin until 10 ms of thread CPU, capped at 2 s of wall so a dead clock still fails.
        while (perf::elapsedCpuUs(start) < 10'000 &&
               std::chrono::steady_clock::now() - wallStart < std::chrono::seconds(2))
        {
        }
        auto const cpu = perf::elapsedCpuUs(start);
        auto const wall = perf::elapsedUs(wallStart);
        BEAST_EXPECT(cpu >= 10'000);
        BEAST_EXPECT(cpu <= wall + 200);
        // Sleeping spends wall time and almost no CPU time.
        auto const sleepStart = perf::threadCpuNow();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        BEAST_EXPECT(perf::elapsedCpuUs(sleepStart) < 10'000);
    }

    void
    testRpcStartup()
    {
        testcase("rpc_startup enables Perf at info");
        auto env = makeEnv();
        BEAST_EXPECT(env->app().getLogs().get("Perf").threshold() == beast::Severity::Info);
        BEAST_EXPECT(env->app().getLogs().get("NetworkOPs").threshold() == beast::Severity::Error);
    }

    void
    testSubmit()
    {
        testcase("txbatch and modify on submit");
        using namespace jtx;
        auto env = makeEnv();
        Account const alice{"alice"};
        Account const bob{"bob"};
        env->fund(XRP(10'000), alice, bob);
        env->close();
        env->app().getJobQueue().rendezvous();

        clearLines();
        (*env)(pay(alice, bob, XRP(10)));
        env->app().getJobQueue().rendezvous();

        auto const batches = events("txbatch");
        if (BEAST_EXPECT(batches.size() == 1))
        {
            auto const& f = batches.front();
            BEAST_EXPECT(hasCounts(f, {"n", "applied", "modify_us", "post_us", "open_txs"}));
            expectCpuFits(f, "modify_cpu_us", "modify_us");
            expectCpuFits(f, "post_cpu_us", "post_us");
            BEAST_EXPECT(!f.contains("lock_us"));
            BEAST_EXPECT(f.at("n") == "1");
            BEAST_EXPECT(f.at("applied") == "1");
            BEAST_EXPECT(f.at("open_txs") == "1");
            expectPostParts(f);
            expectBatchCounts(f, {{"res_ok", 1}, {"local", 1}});
        }

        // The batch hands its one relay to the relay job, which logs it.
        auto const relays = events("txrelay");
        if (BEAST_EXPECT(relays.size() == 1))
        {
            auto const& f = relays.front();
            BEAST_EXPECT(hasCounts(f, {"n", "batches", "wait_us", "us"}));
            BEAST_EXPECT(f.at("n") == "1");
            BEAST_EXPECT(f.at("batches") == "1");
        }

        auto const modifies = events("modify");
        if (BEAST_EXPECT(modifies.size() == 1))
        {
            auto const& f = modifies.front();
            BEAST_EXPECT(hasCounts(f, {"lock_us", "copy_us", "f_us", "base_txs", "changed"}));
            BEAST_EXPECT(f.at("base_txs") == "0");
            BEAST_EXPECT(f.at("changed") == "1");
        }
    }

    void
    testSubmitPopsHeld()
    {
        testcase("txbatch post parts when a held transaction is popped");
        using namespace jtx;
        auto env = makeEnv();
        Account const alice{"alice"};
        Account const bob{"bob"};
        env->fund(XRP(10'000), alice, bob);
        env->close();
        env->app().getJobQueue().rendezvous();

        // The later sequence is held; applying the earlier one pops it into the next batch.
        auto const seq = env->seq(alice);
        clearLines();
        (*env)(pay(alice, bob, XRP(1)), Seq(seq + 1), Ter(terPRE_SEQ));
        (*env)(pay(alice, bob, XRP(1)), Seq(seq));
        env->app().getJobQueue().rendezvous();

        auto const batches = events("txbatch");
        BEAST_EXPECT(batches.size() == 3);
        // The held one is popped from neither a client nor a peer.
        if (batches.size() == 3)
        {
            expectBatchCounts(batches[0], {{"res_preseq", 1}, {"local", 1}});
            expectBatchCounts(batches[1], {{"res_ok", 1}, {"local", 1}});
            expectBatchCounts(batches[2], {{"res_ok", 1}});
        }
        std::uint64_t applied = 0;
        for (auto const& f : batches)
        {
            expectPostParts(f);
            if (hasCounts(f, {"applied"}))
                applied += std::stoull(f.at("applied"));
        }
        BEAST_EXPECT(applied == 2);
        BEAST_EXPECT(env->seq(alice) == seq + 2);
    }

    void
    testSubmitResults()
    {
        testcase("txbatch counts each engine result class");
        using namespace jtx;
        auto env = makeEnv(makeConfig({{Keys::kMinimumTxnInLedgerStandalone, "3"}}));
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env->fund(XRP(10'000), noripple(alice, bob, carol));
        env->close();
        env->app().getJobQueue().rendezvous();

        auto const baseFee = env->current()->fees().base.drops();
        auto const seq = env->seq(alice);
        // Each submit is its own batch; the last one queues once the open ledger is past 3.
        struct Step
        {
            char const* name;
            std::map<std::string, std::uint64_t> expected;
        };
        std::vector<Step> const steps{
            {.name = "applied", .expected = {{"res_ok", 1}, {"local", 1}}},
            {.name = "pre_seq", .expected = {{"res_preseq", 1}, {"local", 1}}},
            {.name = "past_seq", .expected = {{"res_pastseq", 1}, {"local", 1}}},
            {.name = "malformed", .expected = {{"res_other", 1}, {"local", 1}}},
            {.name = "low fee", .expected = {{"res_tel", 1}, {"local", 1}}},
            {.name = "queued", .expected = {{"res_queued", 1}, {"local", 1}}},
        };
        clearLines();
        (*env)(pay(alice, bob, XRP(1)));
        (*env)(pay(alice, bob, XRP(1)), Seq(seq + 5), Ter(terPRE_SEQ));
        (*env)(pay(alice, bob, XRP(1)), Seq(seq), Ter(tefPAST_SEQ));
        (*env)(pay(alice, alice, XRP(1)), Ter(temREDUNDANT));
        (*env)(pay(alice, bob, XRP(1)), Fee(baseFee - 1), Ter(telINSUF_FEE_P));
        env->app().getJobQueue().rendezvous();
        auto batches = events("txbatch");
        clearLines();
        auto const metrics = env->app().getTxQ().getMetrics(*env->current());
        for (auto i = metrics.txInLedger; i <= metrics.txPerLedger; ++i)
            (*env)(noop(bob));
        env->app().getJobQueue().rendezvous();
        clearLines();
        (*env)(noop(carol), Ter(terQUEUED));
        env->app().getJobQueue().rendezvous();
        for (auto& f : events("txbatch"))
            batches.push_back(std::move(f));

        if (BEAST_EXPECT(batches.size() == steps.size()))
        {
            for (std::size_t i = 0; i < steps.size(); ++i)
            {
                testcase(std::string{"txbatch counts: "} + steps[i].name);
                expectBatchCounts(batches[i], steps[i].expected);
            }
        }
    }

    void
    testRelayedDeferred()
    {
        testcase("txbatch counts a peer's transactions as relayed and deferred");
        using namespace jtx;
        auto env = makeEnv();
        Account const alice{"alice"};
        Account const bob{"bob"};
        env->fund(XRP(10'000), alice, bob);
        env->close();
        env->app().getJobQueue().rendezvous();

        auto const peer = makeCapturePeer(*env);
        auto const send = [&](std::uint32_t seq, bool deferred) {
            auto const stx = env->jt(pay(alice, bob, XRP(1)), Seq(seq)).stx;
            Serializer s;
            stx->add(s);
            auto const msg = std::make_shared<protocol::TMTransaction>();
            msg->set_status(protocol::tsCURRENT);
            msg->set_rawtransaction(s.data(), s.size());
            msg->set_deferred(deferred);
            clearLines();
            peer->onMessage(msg);
            env->app().getJobQueue().rendezvous();
            return events("txbatch");
        };

        auto const seq = env->seq(alice);
        auto batches = send(seq, false);
        if (BEAST_EXPECT(batches.size() == 1))
            expectBatchCounts(batches.front(), {{"res_ok", 1}, {"relayed", 1}});
        batches = send(seq + 1, true);
        if (BEAST_EXPECT(batches.size() == 1))
            expectBatchCounts(batches.front(), {{"res_ok", 1}, {"relayed", 1}, {"deferred_in", 1}});
        BEAST_EXPECT(env->seq(alice) == seq + 2);
    }

    void
    testClose(bool parallel)
    {
        testcase(
            std::string("build, accept and advance on close, parallel apply ") +
            (parallel ? "on" : "off"));
        using namespace jtx;
        auto cfg = envconfig();
        cfg->parallelApplyEnabled = parallel;
        auto env = makeEnv(std::move(cfg));
        Account const a{"a"}, b{"b"}, c{"c"}, d{"d"}, e{"e"}, f{"f"};
        env->fund(XRP(10'000), a, b, c, d, e, f);
        env->close();

        (*env)(pay(a, b, XRP(10)));
        (*env)(pay(c, d, XRP(10)));
        (*env)(pay(e, f, XRP(10)));
        env->app().getJobQueue().rendezvous();
        env->app().getNodeStore().waitDeferredWrites();
        clearLines();
        env->close();
        env->app().getJobQueue().rendezvous();
        env->app().getNodeStore().waitDeferredWrites();

        auto const seq = std::to_string(env->closed()->seq());

        auto const builds = events("build");
        if (BEAST_EXPECT(builds.size() == 1))
        {
            auto const& fl = builds.front();
            BEAST_EXPECT(hasCounts(
                fl,
                {"seq",
                 "txs",
                 "scheduled",
                 "groups",
                 "largest",
                 "waves",
                 "workers",
                 "pass0_us",
                 "passes",
                 "total_us"}));
            BEAST_EXPECT(fl.at("seq") == seq);
            BEAST_EXPECT(fl.at("txs") == "3");
            BEAST_EXPECT(fl.at("scheduled") == (parallel ? "1" : "0"));
            BEAST_EXPECT(fl.at("groups") == (parallel ? "3" : "0"));
            BEAST_EXPECT(fl.at("largest") == (parallel ? "1" : "0"));
            BEAST_EXPECT(fl.at("waves") == (parallel ? "1" : "0"));
            // The scheduled first pass's steps run inside it, so together they fit in pass0_us.
            std::vector<std::string> const steps{
                "schedule_us", "fill_us", "groups_us", "overlap_us", "merge_us", "groupsfree_us"};
            if (BEAST_EXPECT(hasCounts(fl, steps)) && BEAST_EXPECT(hasCounts(fl, {"pass0_us"})))
            {
                std::uint64_t sum = 0;
                for (auto const& k : steps)
                    sum += std::stoull(fl.at(k));
                BEAST_EXPECT(sum <= std::stoull(fl.at("pass0_us")));
                if (!parallel)
                    BEAST_EXPECT(sum == 0);
            }
        }

        auto const accepts = events("accept");
        if (BEAST_EXPECT(accepts.size() == 1))
        {
            auto const& fl = accepts.front();
            BEAST_EXPECT(hasCounts(fl, {"seq",
                                        "txs",
                                        "canonical_us",
                                        "build_us",
                                        "accum_apply_us",
                                        "flush_us",
                                        "deferwait_us",
                                        "deferwaits",
                                        "txq_us",
                                        "notify_us",
                                        "censorship_us",
                                        "validate_us",
                                        "consensusbuilt_us",
                                        "disputes_us",
                                        "round_ms",
                                        "lock_us",
                                        "openledger_us",
                                        "feechange_us",
                                        "switchlcl_us",
                                        "total_us"}));
            BEAST_EXPECT(fl.at("seq") == seq);
            BEAST_EXPECT(fl.at("txs") == "3");
            // Three transactions stay far below max_deferred_objects, so the build never waits.
            BEAST_EXPECT(fl.at("deferwait_us") == "0");
            BEAST_EXPECT(fl.at("deferwaits") == "0");
            expectCpuFits(fl, "cpu_us", "total_us");
            // The three steps run inside the build, so together they fit in build_us.
            if (hasCounts(fl, {"accum_apply_us", "flush_us", "txq_us", "build_us"}))
            {
                BEAST_EXPECT(
                    std::stoll(fl.at("accum_apply_us")) + std::stoll(fl.at("flush_us")) +
                        std::stoll(fl.at("txq_us")) <=
                    std::stoll(fl.at("build_us")));
            }
        }

        auto const openAccepts = events("openaccept");
        if (BEAST_EXPECT(openAccepts.size() == 1))
        {
            auto const& fl = openAccepts.front();
            if (BEAST_EXPECT(hasCounts(
                    fl,
                    {"seq",
                     "txs",
                     "skipped",
                     "reapplied",
                     "deserialized",
                     "locals_applied",
                     "locals_skipped",
                     "relayed",
                     "relay_deserialized",
                     "snap_txs",
                     "delta_txs",
                     "snap_us",
                     "lock_us",
                     "under_lock_us",
                     "relay_us",
                     "total_us"})))
            {
                BEAST_EXPECT(fl.at("seq") == seq);
                BEAST_EXPECT(fl.at("txs") == "3");
                BEAST_EXPECT(fl.at("snap_txs") == "3");
                BEAST_EXPECT(fl.at("delta_txs") == "0");
                BEAST_EXPECT(fl.at("skipped") == "3");
                BEAST_EXPECT(fl.at("reapplied") == "0");
                BEAST_EXPECT(
                    std::stoul(fl.at("locals_applied")) + std::stoul(fl.at("locals_skipped")) == 3);
            }
        }

        auto const closes = events("close");
        if (BEAST_EXPECT(closes.size() == 1))
        {
            auto const& fl = closes.front();
            BEAST_EXPECT(hasCounts(
                fl,
                {"seq",
                 "close_ms",
                 "open_ms",
                 "txs",
                 "close_resolution_s",
                 "young_deferred",
                 "pos_batch",
                 "pos_fallback",
                 "unheld_eligible"}));
            BEAST_EXPECT(fl.at("seq") == seq);
            BEAST_EXPECT(fl.at("txs") == "3");
            // Standalone closes take every open transaction.
            BEAST_EXPECT(fl.at("young_deferred") == "0");
            BEAST_EXPECT(fl.at("close_resolution_s") != "0");
        }

        auto const writes = events("nodewrite");
        if (BEAST_EXPECT(writes.size() == 1))
        {
            auto const& fl = writes.front();
            BEAST_EXPECT(hasCounts(fl, {"seq", "objects", "us"}));
            BEAST_EXPECT(fl.at("seq") == seq);
        }

        auto const advances = events("advance");
        BEAST_EXPECT(!advances.empty());
        bool published = false;
        for (auto const& fl : advances)
        {
            BEAST_EXPECT(hasCounts(
                fl,
                {"published",
                 "seq",
                 "find_us",
                 "prevmissing_us",
                 "fetchforhistory_us",
                 "setfullledger_us",
                 "setpubledger_us",
                 "publedger_us",
                 "newpfwork_us",
                 "total_us"}));
            if (fl.contains("published") && fl.at("published") != "0")
            {
                published = true;
                BEAST_EXPECT(fl.at("published") == "1");
                BEAST_EXPECT(fl.at("seq") == seq);
            }
        }
        BEAST_EXPECT(published);
    }

    void
    testCloseTimes()
    {
        testcase("close line carries wall-clock close and open time");
        using namespace jtx;
        using namespace std::chrono;
        auto env = makeEnv();
        env->app().getJobQueue().rendezvous();

        auto const msSinceEpoch = [] {
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        };

        auto const before = msSinceEpoch();
        env->close();
        auto const after = msSinceEpoch();
        auto closes = events("close");
        if (BEAST_EXPECT(closes.size() == 1))
        {
            auto const& fl = closes.front();
            BEAST_EXPECT(hasCounts(
                fl, {"seq", "close_ms", "open_ms", "txs", "close_resolution_s", "young_deferred"}));
            BEAST_EXPECT(fl.at("seq") == std::to_string(env->closed()->seq()));
            auto const closeMs = std::stoll(fl.at("close_ms"));
            BEAST_EXPECT(closeMs >= before && closeMs <= after);
            BEAST_EXPECT(fl.at("open_ms") == "0");
            BEAST_EXPECT(fl.at("txs") == "0");
        }

        std::this_thread::sleep_for(milliseconds{20});
        clearLines();
        env->close();
        closes = events("close");
        if (BEAST_EXPECT(closes.size() == 1))
        {
            auto const& fl = closes.front();
            BEAST_EXPECT(fl.at("seq") == std::to_string(env->closed()->seq()));
            BEAST_EXPECT(hasCounts(fl, {"open_ms"}) && std::stoll(fl.at("open_ms")) >= 20);
        }
    }

    void
    testPeerTx()
    {
        testcase("peertx on close splits the peer transaction receive path");
        using namespace jtx;
        auto env = makeEnv();
        Account const alice{"alice"};
        Account const bob{"bob"};
        env->fund(XRP(10'000), alice, bob);
        env->close();
        env->app().getJobQueue().rendezvous();

        auto const first = makeCapturePeer(*env);
        auto const second = makeCapturePeer(*env);
        auto const stx = env->jt(pay(alice, bob, XRP(1))).stx;
        Serializer s;
        stx->add(s);
        auto const msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());

        // The first copy is checked; the same transaction from a second peer is a duplicate.
        clearLines();
        auto const sent = std::chrono::steady_clock::now();
        first->onMessage(msg);
        env->app().getJobQueue().rendezvous();
        second->onMessage(msg);
        env->close();
        env->app().getJobQueue().rendezvous();
        auto const elapsedUs = static_cast<std::uint64_t>(perf::elapsedUs(sent));

        std::vector<std::string> const keys{
            "seq",
            "msgs",
            "bytes",
            "handle_us",
            "parse_us",
            "route_us",
            "dup",
            "dup_us",
            "queued",
            "unqueued",
            "checked",
            "wait_us",
            "sigs",
            "sig_us",
            "local_us",
            "process_us",
            "check_us"};
        auto lines = events("peertx");
        if (BEAST_EXPECT(lines.size() == 1) && BEAST_EXPECT(hasCounts(lines.front(), keys)))
        {
            auto const& f = lines.front();
            auto const n = [&f](std::string const& k) { return std::stoull(f.at(k)); };
            BEAST_EXPECT(f.at("seq") == std::to_string(env->closed()->seq()));
            BEAST_EXPECT(n("msgs") == 2);
            BEAST_EXPECT(n("bytes") == 2 * Message::messageSize(*msg));
            BEAST_EXPECT(n("dup") == 1);
            BEAST_EXPECT(n("queued") == 1);
            BEAST_EXPECT(n("unqueued") == 0);
            BEAST_EXPECT(n("checked") == 1);
            BEAST_EXPECT(n("sigs") == 1);
            BEAST_EXPECT(n("sig_us") > 0);
            // Each part is timed inside the total it belongs to.
            BEAST_EXPECT(n("parse_us") + n("route_us") <= n("handle_us"));
            BEAST_EXPECT(n("dup_us") <= n("handle_us"));
            BEAST_EXPECT(n("sig_us") + n("local_us") + n("process_us") <= n("check_us"));
            // The one checked job waited no longer than the test ran.
            BEAST_EXPECT(n("wait_us") <= elapsedUs);
        }

        // The next close carries only what arrived after the previous line.
        clearLines();
        env->close();
        env->app().getJobQueue().rendezvous();
        lines = events("peertx");
        if (BEAST_EXPECT(lines.size() == 1) && BEAST_EXPECT(hasCounts(lines.front(), keys)))
        {
            BEAST_EXPECT(lines.front().at("msgs") == "0");
            BEAST_EXPECT(lines.front().at("checked") == "0");
        }
    }

    void
    testTxBatches()
    {
        testcase("txbatches on close counts sealed batches, acknowledgements and certification");
        using namespace jtx;
        auto cfg = envconfig(validator, "");
        cfg->txBatchEnable = true;
        auto env = makeEnv(std::move(cfg));
        Account const alice{"alice"};
        Account const bob{"bob"};
        env->fund(XRP(10'000), alice, bob);
        env->close();
        auto& batches = env->app().getOverlay().txBatches();
        batches.tick();
        env->app().getJobQueue().rendezvous();
        env->close();

        // A validator batches only for peers that take batches.
        HttpRequestType request;
        request.insert(
            "X-Protocol-Ctl", makeFeaturesRequestHeader(false, false, false, false, true));
        auto const peer = makeCapturePeer(*env, std::nullopt, std::move(request));

        clearLines();
        batches.admit(env->jt(pay(alice, bob, XRP(1))).stx);
        batches.admit(env->jt(pay(bob, alice, XRP(1))).stx);
        batches.tick();
        env->app().getJobQueue().rendezvous();
        env->close();
        std::vector<std::string> const keys{
            "seq",
            "sealed",
            "sealed_txs",
            "size_max",
            "received",
            "received_txs",
            "acks_sent",
            "acks_recv",
            "certified",
            "asked",
            "fetched",
            "rejected",
            "excluded",
            "resent",
            "held",
            "certify_acks"};
        auto lines = events("txbatches");
        if (BEAST_EXPECT(lines.size() == 1) && BEAST_EXPECT(hasCounts(lines.front(), keys)))
        {
            auto const& f = lines.front();
            auto const n = [&f](std::string const& k) { return std::stoull(f.at(k)); };
            BEAST_EXPECT(f.at("seq") == std::to_string(env->closed()->seq()));
            BEAST_EXPECT(n("sealed") == 1);
            BEAST_EXPECT(n("sealed_txs") == 2);
            BEAST_EXPECT(n("size_max") == 2);
            BEAST_EXPECT(n("received") == 0);
            BEAST_EXPECT(n("held") >= 1);
            // n - q + 1 for a UNL of this one validator.
            BEAST_EXPECT(n("certify_acks") == 1);
        }

        // The next close carries only what happened after the previous line.
        clearLines();
        env->close();
        lines = events("txbatches");
        if (BEAST_EXPECT(lines.size() == 1) && BEAST_EXPECT(hasCounts(lines.front(), keys)))
            BEAST_EXPECT(lines.front().at("sealed") == "0");

        // A server without the feature writes no txbatches line.
        auto plain = makeEnv();
        plain->close();
        BEAST_EXPECT(events("txbatches").empty());
    }

    void
    testCloseUnheld()
    {
        testcase("close line counts certified batches not held at close by sealing ledger");
        using namespace jtx;
        auto cfg = envconfig(validator, "");
        cfg->txBatchEnable = true;
        auto env = makeEnv(std::move(cfg));
        env->close();
        auto& store = env->app().getOverlay().txBatches().store();
        auto const [aPk, aSk] = randomKeyPair(KeyType::Secp256k1);
        auto const [bPk, bSk] = randomKeyPair(KeyType::Secp256k1);
        auto const now = TxBatchStore::Clock::now();
        auto const lastClosed = env->closed()->seq();
        auto const certify = [&](std::uint32_t d, LedgerIndex sealedIn) {
            store.addAck(uint256{d}, aPk, 1, now, sealedIn);
            store.addAck(uint256{d}, bPk, 2, now, sealedIn);
        };
        // Sealed while the last closed ledger was open: eligible for the closing ledger.
        certify(1, lastClosed);
        certify(2, lastClosed);
        // Sealed in the closing ledger itself.
        certify(3, lastClosed + 1);

        clearLines();
        env->close();
        auto const closes = events("close");
        if (BEAST_EXPECT(closes.size() == 1) &&
            BEAST_EXPECT(hasCounts(closes.front(), {"unheld_eligible"})))
        {
            BEAST_EXPECT(closes.front().at("unheld_eligible") == "2");
            BEAST_EXPECT(!closes.front().contains("unheld_unknown"));
        }

        // A server without the feature counts none.
        auto plain = makeEnv();
        clearLines();
        plain->close();
        auto const plainCloses = events("close");
        if (BEAST_EXPECT(plainCloses.size() == 1) &&
            BEAST_EXPECT(hasCounts(plainCloses.front(), {"unheld_eligible"})))
        {
            BEAST_EXPECT(plainCloses.front().at("unheld_eligible") == "0");
        }
    }

public:
    void
    run() override
    {
        testThreadCpuClock();
        testRpcStartup();
        testSubmit();
        testSubmitPopsHeld();
        testSubmitResults();
        testRelayedDeferred();
        testClose(false);
        testClose(true);
        testCloseTimes();
        testPeerTx();
        testTxBatches();
        testCloseUnheld();
    }
};

BEAST_DEFINE_TESTSUITE(PerfJournal, app, xrpl);

}  // namespace xrpl::test
