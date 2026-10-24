#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/pay.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/overlay/detail/Handshake.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/server/NetworkOPs.h>

#include <xrpl.pb.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace xrpl::test {

using namespace jtx;

class TMTransaction_test : public beast::unit_test::Suite
{
    void
    testFailureDeserializingTransactionIsCharged()
    {
        testcase("Undeserializable Transaction Is Charged");

        Env env{*this, envconfig()};

        auto const peer = makeCapturePeer(env);
        auto const tx = std::make_shared<protocol::TMTransaction>();
        tx->set_status(protocol::tsNEW);

        // Bytes that are not a serialized transaction, so deserialization fails.
        tx->set_rawtransaction("\x01\x02\x03", 3);

        peer->onMessage(tx);
        BEAST_EXPECT(peer->feeCharge() == resource::kFeeInvalidData);
    }

    void
    testRelayedFirstSeenRecorded()
    {
        testcase("A relayed first-seen time is recorded in the open ledger");
        using namespace std::chrono_literals;

        Env env{*this, envconfig()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const peer = makeCapturePeer(env);
        auto const stx = env.jt(pay(alice, bob, XRP(1))).stx;
        Serializer s;
        stx->add(s);
        auto const relayed = txSeenFromMs(txSeenMs(std::chrono::system_clock::now() - 200ms));
        auto const msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());
        msg->set_firstseen(txSeenMs(relayed));

        peer->onMessage(msg);
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.current()->txSeen(stx->getTransactionID()) == relayed);
    }

    // A well-formed payment wrapped in a Transaction first seen at `seen`.
    static std::shared_ptr<Transaction>
    makeSeenTransaction(Env& env, Account const& from, Account const& to, TxSeenTime seen)
    {
        std::string reason;
        auto tx =
            std::make_shared<Transaction>(env.jt(pay(from, to, XRP(1))).stx, reason, env.app());
        tx->setFirstSeen(seen);
        return tx;
    }

    void
    testNetworkOPsRelayCarriesFirstSeen()
    {
        testcase("NetworkOPs relays a transaction with its first-seen time");
        using namespace std::chrono_literals;

        Env env{*this, envconfig()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const peer = makeCapturePeer(env);
        auto const t0 = std::chrono::system_clock::now() - 1h;
        auto tx = makeSeenTransaction(env, alice, bob, t0);
        auto const id = tx->getID();
        env.app().getOPs().processTransaction(tx, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();

        // The stamp in ms, long before any construction-time default.
        auto relayed = 0;
        for (auto const& sent : peer->sentTransactions())
        {
            SerialIter sit(makeSlice(sent.rawtransaction()));
            if (STTx{sit}.getTransactionID() != id)
                continue;
            ++relayed;
            BEAST_EXPECT(sent.firstseen() == txSeenMs(t0));
        }
        BEAST_EXPECT(relayed == 1);
    }

    void
    testRequestedTransactionCarriesFirstSeen()
    {
        testcase("A transaction served on request carries its first-seen time");
        using namespace std::chrono_literals;

        Env env{*this, envconfig()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const t0 = std::chrono::system_clock::now() - 1h;
        auto tx = makeSeenTransaction(env, alice, bob, t0);
        auto const id = tx->getID();
        env.app().getOPs().processTransaction(tx, false, false, NetworkOPs::FailHard::No);
        env.app().getJobQueue().rendezvous();

        // A peer made after the relay sees only the reply to its request.
        env.app().config().txReduceRelayEnable = true;
        HttpRequestType request;
        request.insert("X-Protocol-Ctl", makeFeaturesRequestHeader(false, false, true, false));
        auto const peer = makeCapturePeer(env, std::nullopt, std::move(request));

        auto const get = std::make_shared<protocol::TMGetObjectByHash>();
        get->set_type(protocol::TMGetObjectByHash::otTRANSACTIONS);
        get->set_query(true);
        get->add_objects()->set_hash(id.data(), id.size());
        peer->onMessage(get);
        env.app().getJobQueue().rendezvous();

        auto const sent = peer->sentTransactions();
        BEAST_EXPECT(sent.size() == 1);
        if (!sent.empty())
            BEAST_EXPECT(sent.front().firstseen() == txSeenMs(t0));
    }

    void
    run() override
    {
        testFailureDeserializingTransactionIsCharged();
        testRelayedFirstSeenRecorded();
        testNetworkOPsRelayCarriesFirstSeen();
        testRequestedTransactionCarriesFirstSeen();
    }
};

BEAST_DEFINE_TESTSUITE(TMTransaction, overlay, xrpl);

}  // namespace xrpl::test
