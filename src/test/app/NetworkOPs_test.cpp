#include <test/jtx/CaptureLogs.h>
#include <test/jtx/Env.h>
#include <test/jtx/JTx.h>
#include <test/jtx/amount.h>
#include <test/jtx/did.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>

#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/jss.h>

#include <memory>

namespace xrpl::test {

class NetworkOPs_test : public beast::unit_test::Suite
{
public:
    void
    run() override
    {
        testAllBadHeldTransactions();
        testResubmitMalformed();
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
    testResubmitMalformed()
    {
        using namespace jtx;

        auto const submit = [](Env& env, JTx const& jt) {
            json::Value params{json::ValueType::Object};
            params[jss::tx_blob] = strHex(jt.stx->getSerializer().slice());
            // Without this, the transaction could be applied from LocalTxs.
            params[jss::fail_hard] = true;
            auto const result = env.rpc("json", "submit", params.toStyledString());
            return result[jss::result][jss::engine_result].asString();
        };

        auto const alice = Account{"alice"};

        {
            testcase("Resubmit after the amendment is enabled");

            Env env{*this, testableAmendments() - featureDID};
            env.fund(XRP(1000), alice);
            env.close();

            auto const jt = env.jt(did::setValid(alice));
            BEAST_EXPECT(submit(env, jt) == "temDISABLED");
            BEAST_EXPECT(submit(env, jt) == "temDISABLED");

            env.enableFeature(featureDID);
            env.close();

            BEAST_EXPECT(submit(env, jt) == "tesSUCCESS");
        }

        {
            testcase("Resubmit a malformed transaction");

            Env env{*this};
            env.fund(XRP(1000), alice);
            env.close();

            auto const jt = env.jt(pay(alice, alice, XRP(1)));
            BEAST_EXPECT(submit(env, jt) == "temREDUNDANT");
            BEAST_EXPECT(submit(env, jt) == "temREDUNDANT");
        }
    }
};

BEAST_DEFINE_TESTSUITE(NetworkOPs, app, xrpl);

}  // namespace xrpl::test
