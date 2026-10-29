#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/consensus/RCLConsensus.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/detail/Handshake.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/config/Constants.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapMissingNode.h>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

    // A transaction relayed 400 ms after the network first saw it, aged 300 ms after it arrives:
    // only the relayed time passes txMinAgeAtClose.
    void
    testRelayedFirstSeen(bool fastRounds)
    {
        testcase(
            fastRounds ? "fast_rounds on: a relayed first-seen time is recorded"
                       : "fast_rounds off: local arrival is recorded as first seen");
        using namespace std::chrono_literals;

        Env env{*this, envconfig([fastRounds](std::unique_ptr<Config> cfg) {
                    cfg->consensusFastRounds = fastRounds;
                    return cfg;
                })};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();

        auto const peer = makeCapturePeer(env);
        auto const stx = env.jt(pay(alice, bob, XRP(1))).stx;
        auto const id = stx->getTransactionID();
        Serializer s;
        stx->add(s);
        auto const before = std::chrono::system_clock::now();
        auto const relayed = txSeenFromMs(txSeenMs(before - 400ms));
        auto const msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());
        msg->set_firstseen(txSeenMs(relayed));

        peer->onMessage(msg);
        env.app().getJobQueue().rendezvous();
        auto const seen = env.current()->txSeen(id);
        if (fastRounds)
        {
            BEAST_EXPECT(seen == relayed);
        }
        else
        {
            BEAST_EXPECT(seen && *seen >= before);
        }

        auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
        set->setUnbacked();
        (void)addInitialPositionTxs(
            *env.current(), *set, before + 300ms, ConsensusParms{}.txMinAgeAtClose);
        BEAST_EXPECT(set->hasItem(id) == fastRounds);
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

    // Every relay of `id` the peer was sent.
    static std::vector<protocol::TMTransaction>
    relaysOf(CapturePeer const& peer, uint256 const& id)
    {
        std::vector<protocol::TMTransaction> out;
        for (auto const& sent : peer.sentTransactions())
        {
            SerialIter sit(makeSlice(sent.rawtransaction()));
            if (STTx{sit}.getTransactionID() == id)
                out.push_back(sent);
        }
        return out;
    }

    // True when every send to `peer` ran on a thread other than this one.
    static bool
    sentOffThisThread(ThreadPeer const& peer)
    {
        auto const self = std::this_thread::get_id();
        return !peer.threads().empty() &&
            std::ranges::none_of(peer.threads(), [self](std::thread::id t) { return t == self; });
    }

    // Submit `tx` locally, so its batch applies on this thread, and expect one relay from another.
    void
    expectRelayedAfterBatch(
        Env& env,
        ThreadPeer const& peer,
        std::shared_ptr<Transaction> tx,
        TxSeenTime seen)
    {
        auto const id = tx->getID();
        env.app().getOPs().processTransaction(tx, false, true, NetworkOPs::FailHard::No);
        BEAST_EXPECT(tx->getResult() == tesSUCCESS);
        BEAST_EXPECT(tx->getSubmitResult().broadcast);
        env.app().getJobQueue().rendezvous();

        auto const relays = relaysOf(peer, id);
        if (BEAST_EXPECT(relays.size() == 1))
        {
            BEAST_EXPECT(relays.front().firstseen() == txSeenMs(seen));
            BEAST_EXPECT(!relays.front().deferred());
        }
        BEAST_EXPECT(sentOffThisThread(peer));
    }

    void
    testRelayLocalAfterBatch()
    {
        testcase("A local submit is relayed by a job after its batch returns");
        using namespace std::chrono_literals;

        Env env{*this, envconfig()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env.app().getJobQueue().rendezvous();

        auto const peer = makeCapturePeer<ThreadPeer>(env);
        auto const t0 = std::chrono::system_clock::now() - 1h;
        expectRelayedAfterBatch(env, *peer, makeSeenTransaction(env, alice, bob, t0), t0);
    }

    void
    testQueuedRelayedDeferred()
    {
        testcase("A queued local submit is relayed deferred when it is queued, and only then");
        using namespace std::chrono_literals;

        // Four funding payments fill the three-transaction open ledger, so the next is queued.
        Env env{*this, makeConfig({{Keys::kMinimumTxnInLedgerStandalone, "3"}})};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        Account const dave{"dave"};
        env.fund(XRP(50'000), noripple(alice, bob, carol, dave));
        env.app().getJobQueue().rendezvous();

        auto const peer = makeCapturePeer<ThreadPeer>(env);
        auto const t0 = std::chrono::system_clock::now() - 1h;
        std::string reason;
        auto tx = std::make_shared<Transaction>(env.jt(noop(alice)).stx, reason, env.app());
        tx->setFirstSeen(t0);
        auto const id = tx->getID();
        env.app().getOPs().processTransaction(tx, false, true, NetworkOPs::FailHard::No);
        BEAST_EXPECT(tx->getResult() == terQUEUED);
        BEAST_EXPECT(tx->getSubmitResult().queued);
        BEAST_EXPECT(tx->getSubmitResult().broadcast);
        env.app().getJobQueue().rendezvous();
        auto const relays = relaysOf(*peer, id);
        if (BEAST_EXPECT(relays.size() == 1))
        {
            BEAST_EXPECT(relays.front().firstseen() == txSeenMs(t0));
            BEAST_EXPECT(relays.front().deferred());
        }
        BEAST_EXPECT(sentOffThisThread(*peer));

        // TxQ::accept applies it with its first-seen time, and the HashRouter keeps it from
        // being relayed again.
        env.close();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.current()->txExists(id));
        BEAST_EXPECT(env.current()->txSeen(id) == t0);
        BEAST_EXPECT(relaysOf(*peer, id).size() == 1);

        env.close();
        env.app().getJobQueue().rendezvous();
        BEAST_EXPECT(env.closed()->txExists(id));
        BEAST_EXPECT(relaysOf(*peer, id).size() == 1);
    }

    void
    testRelayInSequenceOrder()
    {
        testcase("One account's transactions are relayed in sequence order");

        Env env{*this, envconfig()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env.app().getJobQueue().rendezvous();

        auto const peer = makeCapturePeer(env);
        auto const seq = env.seq(alice);
        std::vector<uint256> ids;
        for (std::uint32_t i = 0; i < 3; ++i)
        {
            std::string reason;
            auto tx = std::make_shared<Transaction>(
                env.jt(pay(alice, bob, XRP(1)), Seq(seq + i)).stx, reason, env.app());
            ids.push_back(tx->getID());
            env.app().getOPs().processTransaction(tx, false, false, NetworkOPs::FailHard::No);
        }
        env.app().getJobQueue().rendezvous();

        std::vector<uint256> relayed;
        for (auto const& sent : peer->sentTransactions())
        {
            SerialIter sit(makeSlice(sent.rawtransaction()));
            relayed.push_back(STTx{sit}.getTransactionID());
        }
        BEAST_EXPECT(relayed == ids);
        BEAST_EXPECT(env.seq(alice) == seq + 3);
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
        testRelayedFirstSeen(false);
        testRelayedFirstSeen(true);
        testNetworkOPsRelayCarriesFirstSeen();
        testRelayLocalAfterBatch();
        testQueuedRelayedDeferred();
        testRelayInSequenceOrder();
        testRequestedTransactionCarriesFirstSeen();
    }
};

BEAST_DEFINE_TESTSUITE(TMTransaction, overlay, xrpl);

}  // namespace xrpl::test
