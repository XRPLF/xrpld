#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/pay.h>

#include <xrpld/app/ledger/ConsensusTransSetSF.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/SHAMapHash.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <memory>
#include <optional>
#include <utility>

namespace xrpl::test {

using namespace jtx;

class ConsensusTransSetSF_test : public beast::unit_test::Suite
{
    // A node on [tx_relay] `mode` with alice and bob funded and every job run.
    std::unique_ptr<Env>
    makeNode(TxRelayMode mode)
    {
        auto cfg = envconfig();
        cfg->txRelayMode = mode;
        auto env = std::make_unique<Env>(*this, std::move(cfg));
        env->fund(XRP(10'000), Account{"alice"}, Account{"bob"});
        env->close();
        env->app().getJobQueue().rendezvous();
        return env;
    }

    // The wire data of the transaction-set leaf that holds `stx`.
    static Blob
    leafData(STTx const& stx)
    {
        Serializer s;
        s.add32(HashPrefix::TransactionId);
        stx.add(s);
        return s.peekData();
    }

    void
    testFetchedTx(TxRelayMode mode)
    {
        bool const check = mode == TxRelayMode::Check;
        testcase(
            check ? "tx_relay check: a fetched set transaction is cached, not applied"
                  : "tx_relay apply: a fetched set transaction reaches the open ledger");

        auto env = makeNode(mode);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const stx = env->jt(pay(alice, bob, XRP(1))).stx;
        auto const hash = SHAMapHash{stx->getTransactionID()};
        auto const data = leafData(*stx);
        auto const before = env->current()->txCount();

        ConsensusTransSetSF const sf(env->app(), env->app().getTempNodeCache());
        sf.gotNode(false, hash, 0, Blob{data}, SHAMapNodeType::TnTransactionNm);
        if (check)
            BEAST_EXPECT(env->app().getJobQueue().getJobCountTotal(JtTransaction) == 0);
        env->app().getJobQueue().rendezvous();

        // The node stays served to peers acquiring the same set.
        BEAST_EXPECT(sf.getNode(hash) == std::optional<Blob>{data});
        BEAST_EXPECT(env->current()->txExists(stx->getTransactionID()) == !check);
        BEAST_EXPECT(env->current()->txCount() == before + (check ? 0 : 1));
    }

public:
    void
    run() override
    {
        testFetchedTx(TxRelayMode::Check);
        testFetchedTx(TxRelayMode::Apply);
    }
};

BEAST_DEFINE_TESTSUITE(ConsensusTransSetSF, app, xrpl);

}  // namespace xrpl::test
