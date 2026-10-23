#include <test/jtx/Account.h>
#include <test/jtx/CaptureLogs.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/jtx_json.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/server/NetworkOPs.h>

#include <chrono>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace xrpl::test {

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
};

BEAST_DEFINE_TESTSUITE(NetworkOPs, app, xrpl);

}  // namespace xrpl::test
