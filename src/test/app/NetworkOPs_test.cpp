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

#include <xrpld/app/ledger/HeldTransactions.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/rpc/Context.h>
#include <xrpld/rpc/Role.h>
#include <xrpld/rpc/handlers/Handlers.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/net/IPEndpoint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/ApiVersion.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/resource/Charge.h>
#include <xrpl/resource/Consumer.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/resource/ResourceManager.h>
#include <xrpl/server/NetworkOPs.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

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
        testClientSubmitRate();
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
            env.fund(XRP(1000), alice);
            env.close();

            // Held, so the next close replays a set containing only this transaction.
            auto const jtx = env.jt(ticket::create(alice, 1), Seq(env.seq(alice) + 1), Fee(10));
            auto const transactionId = jtx.stx->getTransactionID();

            env(jtx, Ter(terPRE_SEQ));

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
        // A network transaction held as terPRE_SEQ is retried after the gap in its
        // account's sequence is filled and lands in exactly one of the next two ledgers.
        // An unfunded account's transaction is not held: its signer cannot be checked.
        testcase("Held transaction reaches a later ledger");

        using namespace jtx;
        Env env{*this};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const ledgerSeq = env.current()->seq();
        auto const aliceSeq = env.seq(alice);
        auto const jt = env.jt(pay(alice, bob, XRP(10)), Seq(aliceSeq + 1), Fee(10));
        std::string reason;
        auto transaction = std::make_shared<Transaction>(jt.stx, reason, env.app());
        env.app().getOPs().processTransaction(transaction, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECTS(
            transaction->getResult() == terPRE_SEQ, transToken(transaction->getResult()));
        BEAST_EXPECT(transaction->getStatus() == TransStatus::HELD);

        env(noop(alice), Seq(aliceSeq));
        env.close();
        env.close();

        auto& ledgerMaster = env.app().getLedgerMaster();
        auto const first = ledgerMaster.getLedgerBySeq(ledgerSeq);
        auto const second = ledgerMaster.getLedgerBySeq(ledgerSeq + 1);
        if (!BEAST_EXPECT(first && second))
            return;
        auto const id = jt.stx->getTransactionID();
        BEAST_EXPECT(first->txExists(id) != second->txExists(id));
        env.require(Balance(bob, XRP(10'010)));
        BEAST_EXPECT(env.seq(alice) == aliceSeq + 2);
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
        auto const openLedger = env.app().getOpenLedger().current();
        auto const held = SignerCheckedTx::check(*openLedger, next.stx, env.journal);
        BEAST_EXPECT(held.has_value());
        auto& ledgerMaster = env.app().getLedgerMaster();

        std::unique_lock locked{ledgerMaster.peekMutex()};
        auto pop = std::async(std::launch::async, [&] {
            BEAST_EXPECT(ledgerMaster.addHeldTransaction(*held, false, *openLedger));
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
    testClientSubmitRate()
    {
        // client_submit_rate limits each submitting client on its own: a
        // flooding client is refused while another client's submits are
        // accepted, a fee at the open ledger's level still gets in, and admin
        // submits are never refused.
        testcase("Client submit rate limits each client on its own");

        using namespace jtx;
        // One token a second per client, and an open ledger that escalates
        // past three transactions so a base fee no longer gets in.
        Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                    auto& section = cfg->section(Sections::kTransactionQueue);
                    section.set(Keys::kClientSubmitRate, "1");
                    section.set(Keys::kMinimumTxnInLedgerStandalone, "3");
                    return cfg;
                })};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        Account const dave{"dave"};
        env.fund(XRP(10'000), noripple(alice, bob, carol, dave));
        env.close();

        // (c) Admin submits fill the open ledger past its target and are never refused.
        auto const carolSeq = env.seq(carol);
        for (std::uint32_t i = 0; i < 6; ++i)
        {
            auto const jt = env.jt(noop(carol), Seq(carolSeq + i));
            auto const result =
                env.rpc("submit", strHex(jt.stx->getSerializer().slice()))[jss::result];
            BEAST_EXPECT(result[jss::engine_result] != "telCAN_NOT_QUEUE");
        }
        BEAST_EXPECT(
            env.app().getTxQ().getMetrics(*env.current()).openLedgerFeeLevel > TxQ::kBaseLevel);

        auto& resources = env.app().getResourceManager();
        auto flooder = resources.newInboundEndpoint(beast::ip::Endpoint::fromString("192.0.2.1"));
        auto other = resources.newInboundEndpoint(beast::ip::Endpoint::fromString("192.0.2.2"));
        auto submit = [&env](resource::Consumer& client, JTx const& jt) {
            resource::Charge loadType = resource::kFeeReferenceRpc;
            rpc::JsonContext context{
                {
                    .j = env.journal,
                    .app = env.app(),
                    .loadType = loadType,
                    .netOps = env.app().getOPs(),
                    .ledgerMaster = env.app().getLedgerMaster(),
                    .consumer = client,
                    .role = Role::USER,
                    .coro = {},
                    .infoSub = {},
                    .apiVersion = rpc::kApiVersionIfUnspecified,
                },
                json::Value{json::ValueType::Object}};
            context.params[jss::tx_blob] = strHex(jt.stx->getSerializer().slice());
            return doSubmit(context);
        };

        // (a) The flooder's second base-fee submit is refused; the other client's are accepted.
        auto const aliceSeq = env.seq(alice);
        BEAST_EXPECT(
            submit(flooder, env.jt(noop(alice), Seq(aliceSeq)))[jss::engine_result] == "terQUEUED");
        auto const refused = env.jt(noop(alice), Seq(aliceSeq + 1));
        auto const result = submit(flooder, refused);
        BEAST_EXPECT(result[jss::engine_result] == "telCAN_NOT_QUEUE");
        BEAST_EXPECT(result[jss::accepted] == false);
        BEAST_EXPECT(result[jss::broadcast] == false);
        BEAST_EXPECT(!env.current()->txExists(refused.stx->getTransactionID()));
        BEAST_EXPECT(
            submit(other, env.jt(noop(bob), Seq(env.seq(bob))))[jss::engine_result] == "terQUEUED");

        // (b) Over its rate, the flooder's submit at the open ledger's fee level is applied.
        auto const metrics = env.app().getTxQ().getMetrics(*env.current());
        auto const fee = toDrops(metrics.openLedgerFeeLevel, env.current()->fees().base) + 1;
        BEAST_EXPECT(
            submit(flooder, env.jt(noop(dave), Fee(fee)))[jss::engine_result] == "tesSUCCESS");
        BEAST_EXPECT(
            submit(flooder, env.jt(noop(alice), Seq(aliceSeq + 1)))[jss::engine_result] ==
            "telCAN_NOT_QUEUE");
    }
};

BEAST_DEFINE_TESTSUITE(NetworkOPs, app, xrpl);

}  // namespace xrpl::test
