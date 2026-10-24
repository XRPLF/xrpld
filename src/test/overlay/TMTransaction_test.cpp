#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/pay.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/main/Application.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/resource/Fees.h>

#include <xrpl.pb.h>

#include <chrono>
#include <memory>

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

    void
    run() override
    {
        testFailureDeserializingTransactionIsCharged();
        testRelayedFirstSeenRecorded();
    }
};

BEAST_DEFINE_TESTSUITE(TMTransaction, overlay, xrpl);

}  // namespace xrpl::test
