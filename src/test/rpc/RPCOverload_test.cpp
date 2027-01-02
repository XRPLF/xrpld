#include <test/jtx/AbstractClient.h>
#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/JSONRPCClient.h>
#include <test/jtx/WSClient.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/pay.h>

#include <xrpld/core/Config.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/config/Constants.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/Seed.h>
#include <xrpl/protocol/jss.h>

#include <memory>
#include <string>
#include <utility>

namespace xrpl::test {

class RPCOverload_test : public beast::unit_test::Suite
{
public:
    void
    testOverload(bool useWS)
    {
        testcase << "Overload " << (useWS ? "WS" : "HTTP") << " RPC client";
        using namespace jtx;
        Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                    cfg->loadFromString(std::string("[") + Sections::kSigningSupport + "]\ntrue");
                    return noAdmin(std::move(cfg));
                })};

        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);

        std::unique_ptr<AbstractClient> client =
            useWS ? makeWSClient(env.app().config()) : makeJSONRPCClient(env.app().config());

        json::Value tx = json::ValueType::Object;
        tx[jss::tx_json] = pay(alice, bob, XRP(1));
        tx[jss::secret] = toBase58(generateSeed("alice"));

        // Ask the server to repeatedly sign this transaction
        // Signing is a resource heavy transaction, so we want the server
        // to warn and eventually boot us.
        bool warned = false, booted = false;
        for (int i = 0; i < 500 && !booted; ++i)
        {
            auto jv = client->invoke("sign", tx);
            if (!useWS)
                jv = jv[jss::result];
            // When booted, we just get a null json response
            if (jv.isNull())
            {
                booted = true;
            }
            else if (!(jv.isMember(jss::status) && (jv[jss::status] == "success")))
            {
                // Don't use BEAST_EXPECT above b/c it will be called a
                // non-deterministic number of times and the number of tests run
                // should be deterministic
                fail("", __FILE__, __LINE__);
            }

            if (jv.isMember(jss::warning))
                warned = jv[jss::warning] == jss::load;
        }
        BEAST_EXPECT(warned && booted);
    }

    void
    testOverloadOnError(bool useWS)
    {
        testcase << "Overload " << (useWS ? "WS" : "HTTP") << " RPC client on error responses";
        using namespace jtx;
        Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                    cfg->loadFromString(std::string("[") + Sections::kSigningSupport + "]\ntrue");
                    return noAdmin(std::move(cfg));
                })};

        std::unique_ptr<AbstractClient> client =
            useWS ? makeWSClient(env.app().config()) : makeJSONRPCClient(env.app().config());

        // Sending `sign` with empty params charges kFeeHeavyBurdenRpc and
        // returns an RPC error response.
        json::Value const emptyParams = json::ValueType::Object;

        bool warned = false;
        bool booted = false;
        bool warnedOnFirst = false;
        for (int i = 0; i < 500 && !booted; ++i)
        {
            auto jv = client->invoke("sign", emptyParams);
            if (jv.isNull() || jv[jss::result].isNull())
            {
                booted = true;
                break;
            }

            // Both WSClient (for wire WS errors) and JSONRPCClient store the
            // error response object under jv[jss::result].
            json::Value const& errObj = jv[jss::result];
            if (!(errObj.isObject() && errObj.isMember(jss::status) &&
                  errObj[jss::status] == jss::error))
            {
                fail("", __FILE__, __LINE__);
            }

            if (errObj.isMember(jss::warning) && errObj[jss::warning] == jss::load)
            {
                if (i == 0)
                    warnedOnFirst = true;
                warned = true;
            }
        }
        BEAST_EXPECT(!warnedOnFirst);
        BEAST_EXPECT(warned);
        BEAST_EXPECT(booted);
    }

    void
    testWSOverloadClassicCommandError()
    {
        testcase("Overload WS v1 client on RPC error response");
        using namespace jtx;
        Env env{*this, envconfig(noAdmin)};

        // Use classic WS v1 `command` format on a public (noAdmin) server.
        // `gateway_balances` with an unfunded account and api_version 2 charges
        // kFeeHeavyBurdenRpc and returns an `actNotFound` error.
        auto client = makeWSClient(env.app().config(), true, 1);

        json::Value params = json::ValueType::Object;
        params[jss::account] = Account{"unfunded"}.human();
        params[jss::api_version] = 2;

        bool warned = false;
        bool booted = false;
        for (int i = 0; i < 500 && !booted; ++i)
        {
            auto jv = client->invoke("gateway_balances", params);
            if (jv.isNull())
            {
                booted = true;
                break;
            }

            json::Value const& errObj = jv[jss::result];
            if (!(errObj.isObject() && errObj.isMember(jss::status) &&
                  errObj[jss::status] == jss::error && errObj[jss::error] == "actNotFound"))
            {
                fail("", __FILE__, __LINE__);
            }

            if (errObj.isMember(jss::warning) && errObj[jss::warning] == jss::load)
                warned = true;
        }
        BEAST_EXPECT(warned);
        BEAST_EXPECT(booted);
    }

    void
    testWSOverloadInvalidApiVersion()
    {
        testcase("Overload WS RPC client on invalid_API_version error");
        using namespace jtx;
        Env env{*this, envconfig(noAdmin)};

        auto client = makeWSClient(env.app().config(), true, 1);

        // Pre-charge the consumer close to kWarningThreshold (5000 * 32 = 160000)
        // using 52 heavy-burden requests (52 * 3000 = 156000 < 160000), then push
        // it past the threshold with `invalid_API_version` errors (100 each).
        json::Value warmupParams = json::ValueType::Object;
        warmupParams[jss::account] = Account{"unfunded"}.human();
        warmupParams[jss::api_version] = 2;
        bool warnedDuringWarmup = false;
        for (int i = 0; i < 52; ++i)
        {
            auto jv = client->invoke("gateway_balances", warmupParams);
            if (jv.isNull() || jv[jss::result][jss::status] != jss::error)
                fail("", __FILE__, __LINE__);
            if (jv[jss::result].isMember(jss::warning))
                warnedDuringWarmup = true;
        }

        json::Value params = json::ValueType::Object;
        params[jss::api_version] = 999;

        bool warned = false;
        for (int i = 0; i < 200 && !warned; ++i)
        {
            auto jv = client->invoke("server_info", params);
            if (jv.isNull())
                break;

            json::Value const& errObj = jv[jss::result];
            if (!(errObj.isObject() && errObj.isMember(jss::status) &&
                  errObj[jss::status] == jss::error &&
                  errObj[jss::error] == jss::invalid_API_version))
            {
                fail("", __FILE__, __LINE__);
            }

            if (errObj.isMember(jss::warning) && errObj[jss::warning] == jss::load)
                warned = true;
        }
        BEAST_EXPECT(!warnedDuringWarmup);
        BEAST_EXPECT(warned);
    }

    void
    run() override
    {
        testOverload(false /* http */);
        testOverload(true /* ws */);
        testOverloadOnError(false /* http */);
        testOverloadOnError(true /* ws */);
        testWSOverloadClassicCommandError();
        testWSOverloadInvalidApiVersion();
    }
};

BEAST_DEFINE_TESTSUITE(RPCOverload, rpc, xrpl);

}  // namespace xrpl::test
