#include <test/jtx/Account.h>
#include <test/jtx/CaptureLogs.h>
#include <test/jtx/Env.h>
#include <test/jtx/WSClient.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/jtx_json.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/misc/TxQ.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/server/NetworkOPs.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iterator>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * A ReadView that forwards to another view and counts txRead calls, which
 * NetworkOPs makes only while building a transaction's JSON.
 */
class TxReadCountingView : public ReadView
{
    std::shared_ptr<ReadView const> base_;
    mutable std::atomic<int> txReads_{0};

public:
    explicit TxReadCountingView(std::shared_ptr<ReadView const> base) : base_(std::move(base))
    {
    }

    [[nodiscard]] int
    txReads() const
    {
        return txReads_.load();
    }

    [[nodiscard]] LedgerHeader const&
    header() const override
    {
        return base_->header();
    }

    [[nodiscard]] bool
    open() const override
    {
        return base_->open();
    }

    [[nodiscard]] Fees const&
    fees() const override
    {
        return base_->fees();
    }

    [[nodiscard]] Rules const&
    rules() const override
    {
        return base_->rules();
    }

    [[nodiscard]] bool
    exists(Keylet const& k) const override
    {
        return base_->exists(k);
    }

    [[nodiscard]] std::optional<key_type>
    succ(key_type const& key, std::optional<key_type> const& last = std::nullopt) const override
    {
        return base_->succ(key, last);
    }

    [[nodiscard]] SLE::const_pointer
    read(Keylet const& k) const override
    {
        return base_->read(k);
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesBegin() const override
    {
        return base_->slesBegin();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesEnd() const override
    {
        return base_->slesEnd();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesUpperBound(key_type const& key) const override
    {
        return base_->slesUpperBound(key);
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsBegin() const override
    {
        return base_->txsBegin();
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsEnd() const override
    {
        return base_->txsEnd();
    }

    [[nodiscard]] bool
    txExists(key_type const& key) const override
    {
        return base_->txExists(key);
    }

    [[nodiscard]] TxType
    txRead(key_type const& key) const override
    {
        ++txReads_;
        return base_->txRead(key);
    }
};

class NetworkOPs_test : public beast::unit_test::Suite
{
public:
    void
    run() override
    {
        testAllBadHeldTransactions();
        testApplyWithoutMasterMutex();
        testOpenLedgerEmptyDuringModify();
        testHeartbeatWithoutMasterMutex();
        testHeldTransactionReachesLedger();
        testHeldWithoutLedgerMasterMutex();
        testApplyWithoutLedgerMasterMutex();
        testHeldTransactionPopped();
        testProposedTransactionWithoutSubscribers();
        testCurrentLedgerStateOnlyForLocal();
        testAdmissionLimitsClientSubmits();
        testAdmissionOffChangesNothing();
        testAdmissionBoundsOpenLedger();
    }

    void
    testAllBadHeldTransactions()
    {
        // All transactions are already marked as SF_BAD, and we should be able
        // to handle the case properly without an assertion failure
        testcase("No valid transactions in batch");

        std::string logs;

        {
            using namespace jtx;
            auto const alice = Account{"alice"};
            Env env{*this, envconfig(), std::make_unique<CaptureLogs>(&logs), beast::Severity::All};
            env.memoize(env.master);
            env.memoize(alice);

            auto const jtx = env.jt(ticket::create(alice, 1), Seq(1), Fee(10));

            auto const transactionId = jtx.stx->getTransactionID();
            env.app().getHashRouter().setFlags(transactionId, HashRouterFlags::HELD);

            env(jtx, Json(jss::Sequence, 1), Ter(terNO_ACCOUNT));

            env.app().getHashRouter().setFlags(transactionId, HashRouterFlags::BAD);

            env.close();
        }

        BEAST_EXPECT(logs.contains("No transaction to process!"));
    }

    void
    testApplyWithoutMasterMutex()
    {
        // A submitted transaction is applied while another thread holds the
        // master mutex, so a ledger accept does not stall the transaction batch.
        testcase("Apply does not wait for the master mutex");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        std::unique_lock master{env.app().getMasterMutex()};
        auto submit = std::async(std::launch::async, [&] { env(pay(alice, bob, XRP(10))); });
        bool const applied = submit.wait_for(2s) == std::future_status::ready;
        master.unlock();
        submit.get();
        BEAST_EXPECT(applied);

        env.close();
        env.require(Balance(bob, XRP(10'010)));
    }

    void
    testOpenLedgerEmptyDuringModify()
    {
        // OpenLedger::empty answers while a modify is in progress, so the
        // consensus timer does not wait for a transaction batch.
        testcase("OpenLedger::empty does not wait for modify");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        auto& openLedger = env.app().getOpenLedger();

        std::latch entered{1};
        std::latch release{1};
        auto modifier = std::async(std::launch::async, [&] {
            openLedger.modify([&](OpenView&, beast::Journal) {
                entered.count_down();
                release.wait();
                return false;
            });
        });
        entered.wait();

        auto emptyCall = std::async(std::launch::async, [&] { return openLedger.empty(); });
        bool const answered = emptyCall.wait_for(2s) == std::future_status::ready;
        release.count_down();
        modifier.get();
        BEAST_EXPECT(answered);
        BEAST_EXPECT(emptyCall.get());
    }

    void
    testHeartbeatWithoutMasterMutex()
    {
        // The heartbeat runs while another thread holds the master mutex. With
        // no peers it moves the server to DISCONNECTED, which is observable.
        testcase("Heartbeat does not wait for the master mutex");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        auto& ops = env.app().getOPs();
        BEAST_EXPECT(ops.getOperatingMode() == OperatingMode::FULL);

        std::unique_lock master{env.app().getMasterMutex()};
        ops.setStateTimer();
        auto const deadline = std::chrono::steady_clock::now() + 5s;
        while (ops.getOperatingMode() != OperatingMode::DISCONNECTED &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        bool const ran = ops.getOperatingMode() == OperatingMode::DISCONNECTED;
        master.unlock();
        BEAST_EXPECT(ran);
    }

    void
    testHeldTransactionReachesLedger()
    {
        // A network transaction held as terNO_ACCOUNT is retried after its
        // account is funded and lands in exactly one of the next two ledgers.
        testcase("Held transaction reaches a later ledger");

        using namespace jtx;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), bob);
        env.close();
        env.memoize(alice);

        auto const seq = env.current()->seq();
        auto const jt = env.jt(pay(alice, bob, XRP(10)), Seq(seq), Fee(10));
        std::string reason;
        auto transaction = std::make_shared<Transaction>(jt.stx, reason, env.app());
        env.app().getOPs().processTransaction(transaction, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(transaction->getResult() == terNO_ACCOUNT);
        BEAST_EXPECT(transaction->getStatus() == TransStatus::HELD);

        env(pay(env.master, alice, XRP(1'000)));
        env.close();
        env.close();

        auto& ledgerMaster = env.app().getLedgerMaster();
        auto const first = ledgerMaster.getLedgerBySeq(seq);
        auto const second = ledgerMaster.getLedgerBySeq(seq + 1);
        if (!BEAST_EXPECT(first && second))
            return;
        auto const id = jt.stx->getTransactionID();
        BEAST_EXPECT(first->txExists(id) != second->txExists(id));
        env.require(Balance(bob, XRP(10'010)));
        BEAST_EXPECT(env.seq(alice) == seq + 1);
    }

    void
    testHeldWithoutLedgerMasterMutex()
    {
        // Holding and popping a transaction answer while another thread holds
        // LedgerMaster's mutex, as doAccept does across the open-ledger rebuild.
        testcase("Held transactions do not wait for LedgerMaster's mutex");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const seq = env.seq(alice);
        auto const applied = env.jt(pay(alice, bob, XRP(1)), Seq(seq));
        auto const next = env.jt(pay(alice, bob, XRP(1)), Seq(seq + 1));
        std::string reason;
        auto const held = std::make_shared<Transaction>(next.stx, reason, env.app());
        auto& ledgerMaster = env.app().getLedgerMaster();

        std::unique_lock locked{ledgerMaster.peekMutex()};
        auto pop = std::async(std::launch::async, [&] {
            ledgerMaster.addHeldTransaction(held);
            return ledgerMaster.popAcctTransaction(applied.stx);
        });
        bool const answered = pop.wait_for(2s) == std::future_status::ready;
        locked.unlock();
        auto const popped = pop.get();
        BEAST_EXPECT(answered);
        BEAST_EXPECT(popped && popped->getTransactionID() == next.stx->getTransactionID());
        BEAST_EXPECT(!ledgerMaster.popAcctTransaction(applied.stx));
    }

    void
    testApplyWithoutLedgerMasterMutex()
    {
        // A local submission applies, and its batch pops the account's held
        // transactions, while another thread holds LedgerMaster's mutex. The
        // submit runs the batch on its own thread, since the job queue's
        // advance job waits on the held mutex.
        testcase("Apply does not wait for LedgerMaster's mutex");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env.app().getJobQueue().rendezvous();

        auto const jt = env.jt(pay(alice, bob, XRP(10)));
        std::string reason;
        auto transaction = std::make_shared<Transaction>(jt.stx, reason, env.app());

        std::unique_lock locked{env.app().getLedgerMaster().peekMutex()};
        auto submit = std::async(std::launch::async, [&] {
            env.app().getOPs().processTransaction(
                transaction, false, true, NetworkOPs::FailHard::No);
        });
        bool const applied = submit.wait_for(2s) == std::future_status::ready;
        locked.unlock();
        submit.get();
        BEAST_EXPECT(applied);
        BEAST_EXPECT(transaction->getResult() == tesSUCCESS);

        env.close();
        env.require(Balance(bob, XRP(10'010)));
    }

    void
    testHeldTransactionPopped()
    {
        // A network transaction held as terPRE_SEQ is popped into the open
        // ledger when the account's previous sequence applies.
        testcase("Held transaction popped when its predecessor applies");

        using namespace jtx;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const seq = env.seq(alice);
        auto const later = env.jt(pay(alice, bob, XRP(1)), Seq(seq + 1));
        std::string reason;
        auto transaction = std::make_shared<Transaction>(later.stx, reason, env.app());
        env.app().getOPs().processTransaction(transaction, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(transaction->getResult() == terPRE_SEQ);
        BEAST_EXPECT(transaction->getStatus() == TransStatus::HELD);

        env(pay(alice, bob, XRP(1)), Seq(seq));
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.current()->txExists(later.stx->getTransactionID()));
        BEAST_EXPECT(env.seq(alice) == seq + 2);

        env.close();
        env.require(Balance(bob, XRP(10'002)));
    }

    void
    testProposedTransactionWithoutSubscribers()
    {
        // With no transactions_proposed subscriber, publishing a proposed
        // transaction builds no JSON; with one, it builds and sends it.
        testcase("Proposed transaction JSON only for subscribers");

        using namespace jtx;
        using namespace std::chrono_literals;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const jt = env.jt(pay(alice, bob, XRP(1)));
        auto& ops = env.app().getOPs();

        auto const unsubscribed = std::make_shared<TxReadCountingView>(env.current());
        ops.pubProposedTransaction(unsubscribed, jt.stx, tesSUCCESS);
        BEAST_EXPECT(unsubscribed->txReads() == 0);

        auto wsc = makeWSClient(env.app().config());
        json::Value stream{json::ValueType::Object};
        stream[jss::streams] = json::ValueType::Array;
        stream[jss::streams].append("transactions_proposed");
        BEAST_EXPECT(wsc->invoke("subscribe", stream)[jss::status] == "success");

        auto const subscribed = std::make_shared<TxReadCountingView>(env.current());
        ops.pubProposedTransaction(subscribed, jt.stx, tesSUCCESS);
        BEAST_EXPECT(subscribed->txReads() > 0);
        BEAST_EXPECT(wsc->findMsg(5s, [&](auto const& msg) {
            return msg[jss::type] == "transaction" &&
                msg[jss::transaction][jss::hash] == to_string(jt.stx->getTransactionID());
        }));
    }

    void
    testCurrentLedgerStateOnlyForLocal()
    {
        // Fee and sequence state for the submit response is computed for a
        // locally submitted transaction and skipped for one from a peer.
        testcase("Current ledger state only for local submissions");

        using namespace jtx;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();
        auto& ops = env.app().getOPs();
        std::string reason;

        auto local =
            std::make_shared<Transaction>(env.jt(pay(alice, bob, XRP(1))).stx, reason, env.app());
        ops.processTransaction(local, false, true, NetworkOPs::FailHard::No);
        BEAST_EXPECT(local->getResult() == tesSUCCESS);
        BEAST_EXPECT(local->getCurrentLedgerState().has_value());

        auto peer =
            std::make_shared<Transaction>(env.jt(pay(alice, bob, XRP(1))).stx, reason, env.app());
        ops.processTransaction(peer, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(peer->getResult() == tesSUCCESS);
        BEAST_EXPECT(!peer->getCurrentLedgerState().has_value());

        auto const submitted = env.jt(pay(alice, bob, XRP(1)));
        auto const result =
            env.rpc("submit", strHex(submitted.stx->getSerializer().slice()))[jss::result];
        BEAST_EXPECT(result[jss::engine_result] == "tesSUCCESS");
        BEAST_EXPECT(result.isMember(jss::account_sequence_next));
        BEAST_EXPECT(result.isMember(jss::account_sequence_available));
        BEAST_EXPECT(result.isMember(jss::open_ledger_cost));
        BEAST_EXPECT(result.isMember(jss::validated_ledger_index));
    }

    void
    testAdmissionLimitsClientSubmits()
    {
        // With admission on, client submits above this node's share get
        // telCAN_NOT_QUEUE and are neither applied, held nor relayed, while
        // transactions relayed from peers are applied without limit.
        testcase("Admission limits client submits, not relayed transactions");

        using namespace jtx;
        // A share of 1 / 1000 tx/s: the bucket's one starting token, then no
        // refill within the test.
        Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                    auto& section = cfg->section(Sections::kTransactionQueue);
                    section.set(Keys::kAdmissionRate, "1");
                    section.set(Keys::kAdmissionNodes, "1000");
                    return cfg;
                })};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.memoize(alice);
        env.memoize(bob);

        auto relay = [&env](JTx const& jt) {
            std::string reason;
            auto transaction = std::make_shared<Transaction>(jt.stx, reason, env.app());
            env.app().getOPs().processTransaction(
                transaction, false, false, NetworkOPs::FailHard::No);
            env.app().getJobQueue().rendezvous();
            return transaction->getResult();
        };

        // Relayed transactions fund both accounts without using the bucket.
        BEAST_EXPECT(relay(env.jt(pay(env.master, alice, XRP(10'000)))) == tesSUCCESS);
        BEAST_EXPECT(relay(env.jt(pay(env.master, bob, XRP(10'000)))) == tesSUCCESS);
        env.close();
        env.require(Balance(alice, XRP(10'000)));

        // The first client submit takes the one token.
        env(noop(alice));

        // The next is refused before it reaches the open ledger.
        auto const seq = env.seq(alice);
        auto const refused = env.jt(pay(alice, bob, XRP(1)));
        auto const result =
            env.rpc("submit", strHex(refused.stx->getSerializer().slice()))[jss::result];
        BEAST_EXPECT(result[jss::engine_result] == "telCAN_NOT_QUEUE");
        BEAST_EXPECT(result[jss::applied] == false);
        BEAST_EXPECT(result[jss::queued] == false);
        BEAST_EXPECT(result[jss::kept] == false);
        BEAST_EXPECT(result[jss::broadcast] == false);
        BEAST_EXPECT(env.seq(alice) == seq);
        BEAST_EXPECT(!env.current()->txExists(refused.stx->getTransactionID()));

        // Sign-and-submit is a client submit too.
        env.signAndSubmit(env.jt(noop(bob), Ter(telCAN_NOT_QUEUE)));
        BEAST_EXPECT(env.ter() == telCAN_NOT_QUEUE);

        // A relayed transaction still applies with the bucket empty.
        auto const relayed = env.jt(noop(alice), Fee(11));
        BEAST_EXPECT(relay(relayed) == tesSUCCESS);
        BEAST_EXPECT(env.seq(alice) == seq + 1);

        // The refused transaction is not held: later ledgers never include it.
        env.close();
        BEAST_EXPECT(env.closed()->txExists(relayed.stx->getTransactionID()));
        env.close();
        auto const closed = env.closed();
        auto& ledgerMaster = env.app().getLedgerMaster();
        for (auto s = closed->seq() - 1; s <= closed->seq(); ++s)
        {
            auto const ledger = ledgerMaster.getLedgerBySeq(s);
            if (BEAST_EXPECT(ledger))
                BEAST_EXPECT(!ledger->txExists(refused.stx->getTransactionID()));
        }
        env.require(Balance(bob, XRP(10'000)));
    }

    void
    testAdmissionOffChangesNothing()
    {
        // admission_rate absent or 0 admits every client submit.
        testcase("Admission off changes nothing");

        using namespace jtx;
        auto check = [this](std::unique_ptr<Config> cfg) {
            Env env{*this, std::move(cfg)};
            Account const alice{"alice"};
            Account const bob{"bob"};
            env.fund(XRP(10'000), alice, bob);
            env.close();
            auto const seq = env.seq(alice);
            for (int i = 0; i < 50; ++i)
                env(pay(alice, bob, XRP(1)));
            env.signAndSubmit(env.jt(noop(bob)));
            BEAST_EXPECT(env.ter() == tesSUCCESS);
            env.close();
            BEAST_EXPECT(env.seq(alice) == seq + 50);
            auto const closed = env.closed();
            BEAST_EXPECT(std::distance(closed->txs.begin(), closed->txs.end()) == 51);
            BEAST_EXPECT(!env.app().getTxQ().admissionEnabled());
        };

        check(envconfig());
        check(envconfig([](std::unique_ptr<Config> cfg) {
            cfg->section(Sections::kTransactionQueue).set(Keys::kAdmissionRate, "0");
            return cfg;
        }));
    }

    void
    testAdmissionBoundsOpenLedger()
    {
        // With admission on, the open ledger escalates its fee past R x C
        // transactions, so relayed and admitted client submits beyond it are
        // queued for later ledgers; with admission off they all apply at once.
        testcase("Admission bounds the open ledger at R x C");

        using namespace jtx;
        struct Outcome
        {
            std::vector<TER> relayed;
            std::vector<std::string> submitted;
            std::size_t openTxs = 0;
            std::size_t nextOpenTxs = 0;
        };

        auto run = [this](std::unique_ptr<Config> cfg) {
            Env env{*this, std::move(cfg)};
            Account const alice{"alice"};
            Account const bob{"bob"};
            env.memoize(alice);
            env.memoize(bob);

            auto relay = [&env](JTx const& jt) {
                std::string reason;
                auto transaction = std::make_shared<Transaction>(jt.stx, reason, env.app());
                env.app().getOPs().processTransaction(
                    transaction, false, false, NetworkOPs::FailHard::No);
                env.app().getJobQueue().rendezvous();
                return transaction->getResult();
            };

            BEAST_EXPECT(relay(env.jt(pay(env.master, alice, XRP(10'000)))) == tesSUCCESS);
            BEAST_EXPECT(relay(env.jt(pay(env.master, bob, XRP(10'000)))) == tesSUCCESS);
            env.close();

            Outcome out;
            auto const aliceSeq = env.seq(alice);
            for (std::uint32_t i = 0; i < 22; ++i)
                out.relayed.push_back(relay(env.jt(noop(alice), Seq(aliceSeq + i))));

            // Three client submits fit this node's admission share of 5.
            auto const bobSeq = env.seq(bob);
            for (std::uint32_t i = 0; i < 3; ++i)
            {
                auto const jt = env.jt(noop(bob), Seq(bobSeq + i));
                auto const result =
                    env.rpc("submit", strHex(jt.stx->getSerializer().slice()))[jss::result];
                out.submitted.push_back(result[jss::engine_result].asString());
            }
            out.openTxs = env.current()->txCount();

            env.close();
            out.nextOpenTxs = env.current()->txCount();

            // Nothing is dropped: queued transactions apply in the next ledger.
            env.close();
            BEAST_EXPECT(env.seq(alice) == aliceSeq + 22);
            BEAST_EXPECT(env.seq(bob) == bobSeq + 3);
            return out;
        };

        {
            // R = 10 tx/s over 2 nodes and C = 2 s: 20 transactions per ledger
            // at the base fee, one more before escalation, the rest queued.
            auto const out = run(envconfig([](std::unique_ptr<Config> cfg) {
                auto& section = cfg->section(Sections::kTransactionQueue);
                section.set(Keys::kAdmissionRate, "10");
                section.set(Keys::kAdmissionNodes, "2");
                return cfg;
            }));
            for (std::size_t i = 0; i < 21; ++i)
                BEAST_EXPECT(out.relayed[i] == tesSUCCESS);
            BEAST_EXPECT(out.relayed[21] == terQUEUED);
            for (auto const& ter : out.submitted)
                BEAST_EXPECT(ter == "terQUEUED");
            BEAST_EXPECT(out.openTxs == 21);
            BEAST_EXPECT(out.nextOpenTxs == 4);
        }

        {
            // Admission off: every transaction applies to the open ledger.
            auto const out = run(envconfig());
            for (auto const ter : out.relayed)
                BEAST_EXPECT(ter == tesSUCCESS);
            for (auto const& ter : out.submitted)
                BEAST_EXPECT(ter == "tesSUCCESS");
            BEAST_EXPECT(out.openTxs == 25);
            BEAST_EXPECT(out.nextOpenTxs == 0);
        }
    }
};

BEAST_DEFINE_TESTSUITE(NetworkOPs, app, xrpl);

}  // namespace xrpl::test
