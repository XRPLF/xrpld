#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/PerfLines.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/last_ledger_sequence.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>
#include <test/jtx/ticket.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/consensus/RCLConsensus.h>
#include <xrpld/app/ledger/ConsensusTransSetSF.h>
#include <xrpld/app/ledger/TransactionMaster.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/CheckWithoutApply.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/PeerTxStats.h>
#include <xrpld/overlay/SeqRelayTracker.h>
#include <xrpld/overlay/detail/Handshake.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/SHAMapHash.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/config/Constants.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/core/JobTypes.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/Units.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/resource/Charge.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/resource/ResourceManager.h>
#include <xrpl/resource/detail/Tuning.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapMissingNode.h>

#include <boost/asio/io_context.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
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

    // An Env on `cfg`, funded alice and bob, whose Perf lines land in `store`.
    std::unique_ptr<Env>
    makeFunded(std::unique_ptr<Config> cfg, std::shared_ptr<PerfLines::Store> const& store)
    {
        auto env = std::make_unique<Env>(
            *this, withPerfInfo(std::move(cfg)), std::make_unique<PerfLines>(store));
        env->fund(XRP(10'000), Account{"alice"}, Account{"bob"});
        env->close();
        env->app().getJobQueue().rendezvous();
        store->clear();
        return env;
    }

    // A hub on [tx_relay] `mode` and `freeValid`, funded alice and bob, whose Perf lines land in
    // `store`.
    std::unique_ptr<Env>
    makeHub(
        TxRelayMode mode,
        std::shared_ptr<PerfLines::Store> const& store,
        bool freeValid = false)
    {
        auto cfg = envconfig();
        cfg->txRelayMode = mode;
        cfg->txRelayFreeValid = freeValid;
        return makeFunded(std::move(cfg), store);
    }

    // A submission node on [tx_relay] `submit`, funded alice and bob, Perf lines in `store`.
    std::unique_ptr<Env>
    makeSubmitNode(TxRelaySubmit submit, std::shared_ptr<PerfLines::Store> const& store)
    {
        // Funded first, since jtx funds through the client submit path.
        auto env = makeFunded(envconfig(), store);
        env->app().config().txRelaySubmit = submit;
        return env;
    }

    // `from` sends `stx` as a peer TMTransaction; returns once every job it started has run.
    static void
    sendFrom(Env& env, CapturePeer& from, STTx const& stx)
    {
        Serializer s;
        stx.add(s);
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());
        from.onMessage(msg);
        env.app().getJobQueue().rendezvous();
    }

    void
    testCheckModeRelaysWithoutApply()
    {
        testcase("tx_relay check: a hub relays a valid peer transaction without applying it");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const stx = env->jt(pay(alice, bob, XRP(1))).stx;
        auto const id = stx->getTransactionID();

        sendFrom(*env, *from, *stx);
        auto const relays = relaysOf(*other, id);
        if (BEAST_EXPECT(relays.size() == 1))
            BEAST_EXPECT(relays.front().deferred());
        BEAST_EXPECT(relaysOf(*from, id).empty());
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
        BEAST_EXPECT(!env->current()->txExists(id));
    }

    void
    testCheckModeRefuses()
    {
        testcase("tx_relay check: a hub refuses a failing peer transaction without applying it");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env->memoize(carol);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(alice);
        auto const closedSeq = env->closed()->seq();

        std::vector<std::pair<std::string, std::shared_ptr<STTx const>>> const cases{
            {"no account", env->jt(pay(carol, bob, XRP(1)), Seq(1)).stx},
            {"balance below fee", env->jt(pay(alice, bob, XRP(1)), Fee(XRP(20'000).value())).stx},
            {"past sequence", env->jt(pay(alice, bob, XRP(1)), Seq(seq - 1)).stx},
            {"11 ahead", env->jt(pay(alice, bob, XRP(1)), Seq(seq + 11)).stx},
            {"expired", env->jt(pay(alice, bob, XRP(1)), LastLedgerSeq(closedSeq)).stx},
        };
        for (auto const& [name, stx] : cases)
        {
            auto const id = stx->getTransactionID();
            sendFrom(*env, *from, *stx);
            BEAST_EXPECTS(relaysOf(*other, id).empty(), name);
            BEAST_EXPECTS(!env->current()->txExists(id), name);
        }
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
    }

    void
    testCheckModeRelaysAhead()
    {
        testcase("tx_relay check: a hub relays a sequence 1 to 10 ahead");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(alice);
        for (std::uint32_t const ahead : {1u, 10u})
        {
            auto const stx = env->jt(pay(alice, bob, XRP(1)), Seq(seq + ahead)).stx;
            sendFrom(*env, *from, *stx);
            BEAST_EXPECTS(
                relaysOf(*other, stx->getTransactionID()).size() == 1, std::to_string(ahead));
        }
        BEAST_EXPECT(store->events("modify").empty());
    }

    void
    testApplyModeIsStock()
    {
        testcase("tx_relay apply: a hub applies a peer transaction and relays it only if applied");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Apply, store);
        BEAST_EXPECT(Config{}.txRelayMode == TxRelayMode::Apply);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(alice);

        auto const valid = env->jt(pay(alice, bob, XRP(1))).stx;
        sendFrom(*env, *from, *valid);
        BEAST_EXPECT(env->current()->txExists(valid->getTransactionID()));
        auto const relays = relaysOf(*other, valid->getTransactionID());
        if (BEAST_EXPECT(relays.size() == 1))
            BEAST_EXPECT(!relays.front().deferred());
        BEAST_EXPECT(store->events("modify").size() == 1);

        // A sequence ahead of the open ledger's is tried there, held and not relayed.
        auto const ahead = env->jt(pay(alice, bob, XRP(1)), Seq(seq + 2)).stx;
        sendFrom(*env, *from, *ahead);
        BEAST_EXPECT(!env->current()->txExists(ahead->getTransactionID()));
        BEAST_EXPECT(relaysOf(*other, ahead->getTransactionID()).empty());
        BEAST_EXPECT(store->events("modify").size() == 2);
    }

    // alice pays bob `amount` drops at Sequence `seq`, paying `fee` drops.
    static std::shared_ptr<STTx const>
    payAt(Env& env, std::uint32_t seq, std::uint64_t fee, std::int64_t amount = 1)
    {
        return env.jt(pay(Account{"alice"}, Account{"bob"}, drops(amount)), Seq(seq), Fee(fee)).stx;
    }

    // True when `peer` was charged kFeeUselessData.
    static bool
    chargedUseless(CapturePeer const& peer)
    {
        return std::ranges::any_of(
            peer.charges(), [](auto const& c) { return c == resource::kFeeUselessData; });
    }

    // The transaction-set leaf `env` serves for `stx` while acquiring a consensus set, if any.
    static std::optional<Blob>
    servedLeaf(Env& env, STTx const& stx)
    {
        ConsensusTransSetSF const sf(env.app(), env.app().getTempNodeCache());
        return sf.getNode(SHAMapHash{stx.getTransactionID()});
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
    testCheckModeCachesChecked()
    {
        testcase(
            "tx_relay check: a hub serves the set leaf of a transaction that passed its check");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        auto const from = makeCapturePeer(*env);
        auto const second = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(Account{"alice"});
        auto const first = payAt(*env, seq, 40, 1);
        auto const taken = payAt(*env, seq, 40, 2);

        sendFrom(*env, *from, *first);
        BEAST_EXPECT(relaysOf(*other, first->getTransactionID()).size() == 1);
        BEAST_EXPECT(env->app().getMasterTransaction().fetchFromCache(first->getTransactionID()));
        BEAST_EXPECT(servedLeaf(*env, *first) == std::optional<Blob>{leafData(*first)});

        // Passed the check but not relayed, as its sequence is taken: still in a set it may reach.
        sendFrom(*env, *second, *taken);
        BEAST_EXPECT(relaysOf(*other, taken->getTransactionID()).empty());
        BEAST_EXPECT(servedLeaf(*env, *taken) == std::optional<Blob>{leafData(*taken)});
        BEAST_EXPECT(!env->current()->txExists(first->getTransactionID()));
    }

    void
    testCheckModeRefusedNotCached()
    {
        testcase("tx_relay check: a hub does not cache a transaction its check refused");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const carol{"carol"};
        env->memoize(carol);
        auto const from = makeCapturePeer(*env);
        auto const unfunded = env->jt(pay(carol, Account{"bob"}, XRP(1)), Seq(1)).stx;

        sendFrom(*env, *from, *unfunded);
        BEAST_EXPECT(
            !env->app().getMasterTransaction().fetchFromCache(unfunded->getTransactionID()));
        BEAST_EXPECT(!servedLeaf(*env, *unfunded));
    }

    void
    testSeqBoundRefusesSameSequence()
    {
        testcase(
            "tx_relay check: a hub refuses a second transaction for a sequence at no higher fee");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        auto const from = makeCapturePeer(*env);
        auto const second = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(Account{"alice"});
        auto const first = payAt(*env, seq, 40, 1);
        auto const equal = payAt(*env, seq, 40, 2);
        auto const lower = payAt(*env, seq, 30, 3);

        sendFrom(*env, *from, *first);
        BEAST_EXPECT(relaysOf(*other, first->getTransactionID()).size() == 1);
        sendFrom(*env, *from, *equal);
        BEAST_EXPECT(relaysOf(*other, equal->getTransactionID()).empty());
        sendFrom(*env, *second, *lower);
        BEAST_EXPECT(relaysOf(*other, lower->getTransactionID()).empty());
        BEAST_EXPECT(
            env->app().getOverlay().seqRelay().recorded(
                Account{"alice"}.id(), SeqProxy::rawSequence(seq)) == first->getTransactionID());
    }

    void
    testSeqBoundReplaces()
    {
        testcase("tx_relay check: a hub relays a replacement only above 25% over the fee level");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const seq = env->seq(Account{"alice"});
        auto const first = payAt(*env, seq, 40, 1);
        auto const exact = payAt(*env, seq, 50, 2);
        auto const raised = payAt(*env, seq, 51, 3);
        auto const third = payAt(*env, seq, 56, 4);
        auto const& tracker = env->app().getOverlay().seqRelay();
        auto const key = SeqProxy::rawSequence(seq);

        sendFrom(*env, *from, *first);
        sendFrom(*env, *from, *exact);
        BEAST_EXPECT(relaysOf(*other, exact->getTransactionID()).empty());
        BEAST_EXPECT(tracker.recorded(Account{"alice"}.id(), key) == first->getTransactionID());
        sendFrom(*env, *from, *raised);
        BEAST_EXPECT(relaysOf(*other, raised->getTransactionID()).size() == 1);
        BEAST_EXPECT(tracker.recorded(Account{"alice"}.id(), key) == raised->getTransactionID());
        sendFrom(*env, *from, *third);
        BEAST_EXPECT(relaysOf(*other, third->getTransactionID()).empty());
        BEAST_EXPECT(tracker.recorded(Account{"alice"}.id(), key) == raised->getTransactionID());
    }

    void
    testSeqBoundExpires()
    {
        testcase(
            "tx_relay check: a sequence record clears once the closed ledger passes it or 8 "
            "ledgers on");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const from = makeCapturePeer(*env);
        auto const& tracker = env->app().getOverlay().seqRelay();
        auto const seq = env->seq(alice);
        auto const bobSeq = env->seq(bob);
        auto const first = payAt(*env, seq, 40);
        auto const bobs = env->jt(pay(bob, alice, drops(1)), Seq(bobSeq), Fee(40)).stx;
        sendFrom(*env, *from, *first);
        sendFrom(*env, *from, *bobs);
        BEAST_EXPECT(tracker.recorded(alice.id(), SeqProxy::rawSequence(seq)).has_value());

        // The closed ledger takes alice's sequence; her next transaction finds the record gone.
        (*env)(noop(alice), Seq(seq));
        env->close();
        env->app().getJobQueue().rendezvous();
        sendFrom(*env, *from, *payAt(*env, seq + 1, 40));
        BEAST_EXPECT(!tracker.recorded(alice.id(), SeqProxy::rawSequence(seq)));
        BEAST_EXPECT(tracker.size(alice.id()) == 1);

        // bob's record is held for 8 ledgers after the one it was recorded in.
        for (int i = 0; i < 6; ++i)
            env->close();
        env->app().getJobQueue().rendezvous();
        BEAST_EXPECT(tracker.recorded(bob.id(), SeqProxy::rawSequence(bobSeq)).has_value());
        env->close();
        env->app().getJobQueue().rendezvous();
        BEAST_EXPECT(!tracker.recorded(bob.id(), SeqProxy::rawSequence(bobSeq)));
    }

    void
    testSeqBoundPerAccount()
    {
        testcase("tx_relay check: a flood of tickets keeps every ticket's record");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const& tracker = env->app().getOverlay().seqRelay();
        std::uint32_t const firstTicket = env->seq(alice) + 1;
        std::uint32_t const tickets = 13;
        (*env)(ticket::create(alice, tickets));
        env->close();
        env->app().getJobQueue().rendezvous();

        auto const ticketPay = [&](std::uint32_t t, std::int64_t amount) {
            return env->jt(pay(alice, bob, drops(amount)), ticket::Use(t), Fee(40)).stx;
        };
        auto const firstPay = ticketPay(firstTicket, 1);
        for (std::uint32_t t = firstTicket; t < firstTicket + tickets; ++t)
        {
            auto const stx = t == firstTicket ? firstPay : ticketPay(t, 1);
            sendFrom(*env, *from, *stx);
            BEAST_EXPECT(relaysOf(*other, stx->getTransactionID()).size() == 1);
        }
        BEAST_EXPECTS(
            tracker.size(alice.id()) == tickets, std::to_string(tracker.size(alice.id())));
        for (std::uint32_t t = firstTicket; t < firstTicket + tickets; ++t)
        {
            BEAST_EXPECTS(
                tracker.recorded(alice.id(), SeqProxy::rawTicket(t)).has_value(),
                std::to_string(t - firstTicket));
        }

        // A second transaction for the first ticket still meets its record.
        auto const again = ticketPay(firstTicket, 2);
        sendFrom(*env, *from, *again);
        BEAST_EXPECT(relaysOf(*other, again->getTransactionID()).empty());
        BEAST_EXPECT(
            tracker.recorded(alice.id(), SeqProxy::rawTicket(firstTicket)) ==
            firstPay->getTransactionID());
    }

    void
    testSeqBoundTotal()
    {
        testcase("SeqRelayTracker holds at most its bound in all, least recently recorded out");
        SeqRelayTracker tracker{25, 4};
        CheckedTx const checked{.feeLevel = FeeLevel64{256}, .accountSeq = 1};
        std::vector<AccountID> accounts;
        accounts.reserve(6);
        for (int i = 0; i < 6; ++i)
            accounts.push_back(Account{"flood" + std::to_string(i)}.id());
        auto const key = SeqProxy::rawSequence(1);
        auto record = [&](std::size_t i, std::uint64_t id, FeeLevel64 level) {
            return tracker.admit(
                accounts[i],
                key,
                uint256{id},
                CheckedTx{.feeLevel = level, .accountSeq = checked.accountSeq},
                std::nullopt);
        };
        for (std::size_t i = 0; i < 4; ++i)
            BEAST_EXPECT(record(i, i + 1, checked.feeLevel) == SeqRelayTracker::Verdict::Pass);
        BEAST_EXPECT(tracker.size() == 4);

        // A replacement counts as recorded now, so account 0 outlives account 1.
        BEAST_EXPECT(record(0, 100, FeeLevel64{321}) == SeqRelayTracker::Verdict::Pass);
        BEAST_EXPECT(record(4, 5, checked.feeLevel) == SeqRelayTracker::Verdict::Pass);
        BEAST_EXPECT(record(5, 6, checked.feeLevel) == SeqRelayTracker::Verdict::Pass);
        BEAST_EXPECTS(tracker.size() == 4, std::to_string(tracker.size()));
        BEAST_EXPECT(!tracker.recorded(accounts[1], key));
        BEAST_EXPECT(!tracker.recorded(accounts[2], key));
        BEAST_EXPECT(tracker.recorded(accounts[0], key) == uint256{std::uint64_t{100}});
        BEAST_EXPECT(tracker.recorded(accounts[3], key) == uint256{std::uint64_t{4}});
        BEAST_EXPECT(tracker.recorded(accounts[5], key) == uint256{std::uint64_t{6}});
    }

    void
    testSeqBoundRefusedPeers()
    {
        testcase("SeqRelayTracker charges a 17th peer's first refusal; client refusals uncounted");
        SeqRelayTracker tracker{25};
        auto const account = Account{"alice"}.id();
        auto const key = SeqProxy::rawSequence(1);
        CheckedTx const checked{.feeLevel = FeeLevel64{256}, .accountSeq = 1};
        auto const admit = [&](std::uint64_t id, std::optional<Peer::ID> from) {
            return tracker.admit(account, key, uint256{id}, checked, from);
        };
        BEAST_EXPECT(admit(1, std::nullopt) == SeqRelayTracker::Verdict::Pass);
        BEAST_EXPECT(admit(2, std::nullopt) == SeqRelayTracker::Verdict::Refuse);
        for (Peer::ID peer = 1; peer <= SeqRelayTracker::kMaxRefusedPeers; ++peer)
        {
            BEAST_EXPECTS(
                admit(100 + peer, peer) == SeqRelayTracker::Verdict::Refuse, std::to_string(peer));
        }
        BEAST_EXPECT(admit(3, std::nullopt) == SeqRelayTracker::Verdict::Refuse);
        BEAST_EXPECT(
            admit(200, SeqRelayTracker::kMaxRefusedPeers + 1) == SeqRelayTracker::Verdict::Charge);
    }

    void
    testSeqBoundCharges()
    {
        testcase("tx_relay check: a peer is charged from its second refused transaction for a key");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        auto const from = makeCapturePeer(*env);
        auto const second = makeCapturePeer(*env);
        auto const seq = env->seq(Account{"alice"});

        sendFrom(*env, *from, *payAt(*env, seq, 40, 1));
        sendFrom(*env, *from, *payAt(*env, seq, 40, 2));
        BEAST_EXPECT(!chargedUseless(*from));
        sendFrom(*env, *from, *payAt(*env, seq, 30, 3));
        BEAST_EXPECT(chargedUseless(*from));
        sendFrom(*env, *second, *payAt(*env, seq, 35, 4));
        BEAST_EXPECT(!chargedUseless(*second));
    }

    void
    testSeqBoundApplyMode()
    {
        testcase("tx_relay apply: a hub keeps no sequence records");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Apply, store);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const first = payAt(*env, env->seq(Account{"alice"}), 40);
        sendFrom(*env, *from, *first);
        BEAST_EXPECT(env->current()->txExists(first->getTransactionID()));
        BEAST_EXPECT(relaysOf(*other, first->getTransactionID()).size() == 1);
        BEAST_EXPECT(env->app().getOverlay().seqRelay().size() == 0);
    }

    // Submits `stx` as a local client; returns its Transaction once every job it started has run.
    static std::shared_ptr<Transaction>
    submitLocal(
        Env& env,
        std::shared_ptr<STTx const> const& stx,
        NetworkOPs::FailHard failType = NetworkOPs::FailHard::No)
    {
        std::string reason;
        auto tx = std::make_shared<Transaction>(stx, reason, env.app());
        env.app().getOPs().processTransaction(tx, false, true, failType);
        env.app().getJobQueue().rendezvous();
        return tx;
    }

    // The submit RPC's result for `stx`, once every job it started has run.
    static json::Value
    submitRpc(Env& env, STTx const& stx)
    {
        auto result = env.rpc("submit", strHex(stx.getSerializer().slice()))[jss::result];
        env.app().getJobQueue().rendezvous();
        return result;
    }

    void
    testSubmitCheckRelaysWithoutApply()
    {
        testcase("tx_relay submit=check: a client submit is checked once and relayed, not applied");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeSubmitNode(TxRelaySubmit::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const peer = makeCapturePeer(*env);
        auto const before = env->current()->txCount();
        auto const seq = env->seq(alice);
        auto const stx = env->jt(pay(alice, bob, XRP(1)), Seq(seq)).stx;
        auto const id = stx->getTransactionID();

        auto const tx = submitLocal(*env, stx);
        BEAST_EXPECT(tx->getResult() == terQUEUED);
        BEAST_EXPECT(tx->getStatus() == TransStatus::HELD);
        auto const submitted = tx->getSubmitResult();
        BEAST_EXPECT(submitted.queued);
        BEAST_EXPECT(submitted.broadcast);
        BEAST_EXPECT(!submitted.applied);
        BEAST_EXPECT(!submitted.kept);
        auto const relays = relaysOf(*peer, id);
        if (BEAST_EXPECT(relays.size() == 1))
            BEAST_EXPECT(relays.front().deferred());
        BEAST_EXPECT(!env->app().getHashRouter().shouldRelay(id));

        // The RPC answers the next sequence from the closed ledger, as a batch validator does.
        auto const next = env->jt(pay(alice, bob, XRP(1)), Seq(seq + 1)).stx;
        auto const result = submitRpc(*env, *next);
        BEAST_EXPECT(result[jss::engine_result] == "terQUEUED");
        BEAST_EXPECT(result[jss::accepted] == true);
        BEAST_EXPECT(result[jss::queued] == true);
        BEAST_EXPECT(result[jss::broadcast] == true);
        BEAST_EXPECT(result[jss::applied] == false);
        BEAST_EXPECT(result[jss::kept] == false);
        BEAST_EXPECT(!result.isMember(jss::open_ledger_cost));
        BEAST_EXPECT(relaysOf(*peer, next->getTransactionID()).size() == 1);

        BEAST_EXPECT(env->current()->txCount() == before);
        BEAST_EXPECT(!env->current()->txExists(id));
        BEAST_EXPECT(env->app().getTxQ().getMetrics(*env->current()).txCount == 0);
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
    }

    void
    testSubmitCheckRefuses()
    {
        testcase("tx_relay submit=check: a failing client submit is refused and not relayed");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeSubmitNode(TxRelaySubmit::Check, store);
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env->memoize(carol);
        auto const peer = makeCapturePeer(*env);
        auto const before = env->current()->txCount();
        auto const seq = env->seq(alice);

        std::vector<std::pair<TER, std::shared_ptr<STTx const>>> const cases{
            {terNO_ACCOUNT, env->jt(pay(carol, bob, XRP(1)), Seq(1)).stx},
            {terINSUF_FEE_B, env->jt(pay(alice, bob, XRP(1)), Fee(XRP(20'000).value())).stx},
            {tefPAST_SEQ, env->jt(pay(alice, bob, XRP(1)), Seq(seq - 1)).stx},
            {terPRE_SEQ, env->jt(pay(alice, bob, XRP(1)), Seq(seq + 11)).stx},
        };
        for (auto const& [ter, stx] : cases)
        {
            auto const name = transToken(ter);
            auto const tx = submitLocal(*env, stx);
            BEAST_EXPECTS(tx->getResult() == ter, name + " " + transToken(tx->getResult()));
            BEAST_EXPECTS(tx->getStatus() == TransStatus::INVALID, name);
            BEAST_EXPECTS(!tx->getSubmitResult().any(), name);
            BEAST_EXPECTS(relaysOf(*peer, stx->getTransactionID()).empty(), name);
            BEAST_EXPECTS(!env->current()->txExists(stx->getTransactionID()), name);
        }
        BEAST_EXPECT(env->current()->txCount() == before);
        BEAST_EXPECTS(
            store->events("modify").empty(), std::to_string(store->events("modify").size()));
    }

    void
    testSubmitCheckSameSequence()
    {
        testcase("tx_relay submit=check: a second client submit for a sequence at an equal fee");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeSubmitNode(TxRelaySubmit::Check, store);
        auto const peer = makeCapturePeer(*env);
        auto const seq = env->seq(Account{"alice"});
        auto const first = payAt(*env, seq, 40, 1);
        auto const equal = payAt(*env, seq, 40, 2);

        BEAST_EXPECT(submitLocal(*env, first)->getResult() == terQUEUED);
        BEAST_EXPECT(relaysOf(*peer, first->getTransactionID()).size() == 1);
        auto const second = submitLocal(*env, equal);
        BEAST_EXPECTS(second->getResult() == telCAN_NOT_QUEUE_FEE, transToken(second->getResult()));
        BEAST_EXPECT(second->getStatus() == TransStatus::INVALID);
        BEAST_EXPECT(relaysOf(*peer, equal->getTransactionID()).empty());
        BEAST_EXPECT(store->events("modify").empty());
    }

    void
    testSubmitApplyIsStock()
    {
        testcase("tx_relay submit=apply: the open ledger takes a client submit and relays it");
        BEAST_EXPECT(Config{}.txRelaySubmit == TxRelaySubmit::Apply);
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeSubmitNode(TxRelaySubmit::Apply, store);
        auto const peer = makeCapturePeer(*env);
        auto const before = env->current()->txCount();
        auto const stx = env->jt(pay(Account{"alice"}, Account{"bob"}, XRP(1))).stx;

        auto const tx = submitLocal(*env, stx);
        BEAST_EXPECT(tx->getResult() == tesSUCCESS);
        BEAST_EXPECT(tx->getSubmitResult().applied);
        BEAST_EXPECT(env->current()->txExists(stx->getTransactionID()));
        BEAST_EXPECT(env->current()->txCount() == before + 1);
        auto const relays = relaysOf(*peer, stx->getTransactionID());
        if (BEAST_EXPECT(relays.size() == 1))
            BEAST_EXPECT(!relays.front().deferred());
        BEAST_EXPECT(store->events("modify").size() == 1);
    }

    void
    testSubmitCheckFailHard()
    {
        testcase("tx_relay submit=check: a fail-hard client submit keeps the open-ledger path");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeSubmitNode(TxRelaySubmit::Check, store);
        auto const stx = env->jt(pay(Account{"alice"}, Account{"bob"}, XRP(1))).stx;

        auto const tx = submitLocal(*env, stx, NetworkOPs::FailHard::Yes);
        BEAST_EXPECT(tx->getResult() == tesSUCCESS);
        BEAST_EXPECT(tx->getSubmitResult().applied);
        BEAST_EXPECT(env->current()->txExists(stx->getTransactionID()));
        BEAST_EXPECT(store->events("modify").size() == 1);
    }

    // Transactions in one flood from one peer.
    static constexpr std::size_t kFloodTxs = 5'000;
    // Sequences each flood account signs, all within the check's 10-ahead window.
    static constexpr std::size_t kFloodSeqs = 10;

    // `count` distinct payments to bob that pass the check, kFloodSeqs from each funded account.
    static std::vector<std::shared_ptr<STTx const>>
    validFlood(Env& env, std::size_t count = kFloodTxs)
    {
        Account const bob{"bob"};
        std::vector<Account> senders;
        for (std::size_t i = 0; i < (count + kFloodSeqs - 1) / kFloodSeqs; ++i)
        {
            senders.emplace_back("flood" + std::to_string(i), KeyType::Ed25519);
            env.fund(XRP(1'000), senders.back());
            // Closes often enough that funding never meets an escalated open ledger fee.
            if (senders.size() % 50 == 0)
                env.close();
        }
        env.close();
        env.app().getJobQueue().rendezvous();
        std::vector<std::shared_ptr<STTx const>> out;
        out.reserve(count);
        for (auto const& sender : senders)
        {
            auto const seq = env.seq(sender);
            for (std::uint32_t k = 0; k < kFloodSeqs && out.size() < count; ++k)
                out.push_back(env.jt(pay(sender, bob, drops(1)), Seq(seq + k), Fee(10)).stx);
        }
        return out;
    }

    // kFloodTxs distinct payments from an account that does not exist, so the check refuses them.
    static std::vector<std::shared_ptr<STTx const>>
    unfundedFlood(Env& env)
    {
        Account const carol{"carol", KeyType::Ed25519};
        env.memoize(carol);
        std::vector<std::shared_ptr<STTx const>> out;
        out.reserve(kFloodTxs);
        for (std::uint32_t i = 1; i <= kFloodTxs; ++i)
            out.push_back(env.jt(pay(carol, Account{"bob"}, drops(1)), Seq(i), Fee(10)).stx);
        return out;
    }

    // `txs` with each signature altered, so every signature check fails.
    static std::vector<std::shared_ptr<STTx const>>
    badSignatures(std::vector<std::shared_ptr<STTx const>> const& txs)
    {
        std::vector<std::shared_ptr<STTx const>> out;
        out.reserve(txs.size());
        for (auto const& tx : txs)
        {
            Serializer s;
            tx->add(s);
            auto bytes = s.getData();
            auto const sig = tx->getFieldVL(sfTxnSignature);
            auto const at = std::ranges::search(bytes, sig).begin();
            *at ^= 0xff;
            SerialIter sit(makeSlice(bytes));
            out.push_back(std::make_shared<STTx const>(sit));
        }
        return out;
    }

    // What one peer paid for a flood, and whether its charges dropped it.
    struct FloodCost
    {
        std::int64_t cost = 0;
        bool dropped = false;
    };

    // One new peer sends `txs` as TMTransaction messages. Its charges apply only once the flood
    // was checked, onto a balance one unit under the drop threshold, as a peer relaying near that
    // rate carries.
    static FloodCost
    flood(Env& env, std::vector<std::shared_ptr<STTx const>> const& txs)
    {
        auto& overlay = env.app().getOverlay();
        boost::asio::io_context ioContext;
        auto const from = makeCapturePeer(env, std::nullopt, {}, &ioContext);
        auto const disconnects = overlay.getPeerDisconnectCharges();
        for (std::size_t i = 0; i < txs.size(); ++i)
        {
            Serializer s;
            txs[i]->add(s);
            auto msg = std::make_shared<protocol::TMTransaction>();
            msg->set_status(protocol::tsNEW);
            msg->set_rawtransaction(s.data(), s.size());
            from->receive(protocol::mtTRANSACTION, msg);
            // Stays under maxTransactions, so no message meets a full transaction queue.
            if (i % 100 == 99)
                env.app().getJobQueue().rendezvous();
        }
        env.app().getJobQueue().rendezvous();

        auto usage = env.app().getResourceManager().newInboundEndpoint(from->getRemoteAddress());
        usage.charge(
            resource::Charge((resource::kDropThreshold * resource::kDecayWindowSeconds) - 1));
        ioContext.poll();

        FloodCost out;
        for (auto const& c : from->charges())
            out.cost += c.cost();
        out.dropped = overlay.getPeerDisconnectCharges() > disconnects;
        return out;
    }

    void
    testFreeValidFlood(bool freeValid)
    {
        testcase(
            freeValid ? "tx_relay free_valid=1: a flood of valid transactions costs nothing"
                      : "tx_relay free_valid=0: a flood of valid transactions passes the drop "
                        "threshold");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store, freeValid);
        auto const [cost, dropped] = flood(*env, validFlood(*env));
        if (freeValid)
        {
            BEAST_EXPECTS(cost == 0, std::to_string(cost));
            BEAST_EXPECT(!dropped);
        }
        else
        {
            BEAST_EXPECTS(
                cost == static_cast<std::int64_t>(kFloodTxs) * resource::kFeeTrivialPeer.cost(),
                std::to_string(cost));
            BEAST_EXPECT(dropped);
        }
    }

    void
    testFreeValidChargesRefused()
    {
        testcase("tx_relay free_valid=1: invalid-signature and unfunded floods cost as before");
        auto const costOf = [this](bool freeValid, bool badSignature) {
            auto const store = std::make_shared<PerfLines::Store>();
            auto env = makeHub(TxRelayMode::Check, store, freeValid);
            auto const txs = unfundedFlood(*env);
            return flood(*env, badSignature ? badSignatures(txs) : txs);
        };
        auto const n = static_cast<std::int64_t>(kFloodTxs);
        for (bool const badSignature : {true, false})
        {
            auto const before = costOf(false, badSignature);
            auto const after = costOf(true, badSignature);
            auto const each = resource::kFeeTrivialPeer.cost() +
                (badSignature ? resource::kFeeInvalidSignature.cost() : 0);
            BEAST_EXPECTS(before.cost == n * each, std::to_string(before.cost));
            BEAST_EXPECTS(after.cost == before.cost, std::to_string(after.cost));
            BEAST_EXPECT(before.dropped);
            BEAST_EXPECT(after.dropped);
        }
    }

    void
    testFreeValidChargesDuplicate()
    {
        testcase("tx_relay free_valid=1: a second copy of a relayed transaction is charged");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store, true);
        auto const from = makeCapturePeer(*env);
        auto const stx = env->jt(pay(Account{"alice"}, Account{"bob"}, XRP(1))).stx;
        Serializer s;
        stx->add(s);
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());

        from->receive(protocol::mtTRANSACTION, msg);
        env->app().getJobQueue().rendezvous();
        auto const first = from->charges();
        BEAST_EXPECT(std::ranges::all_of(first, [](auto const& c) { return c.cost() == 0; }));
        from->receive(protocol::mtTRANSACTION, msg);
        env->app().getJobQueue().rendezvous();
        auto const both = from->charges();
        if (BEAST_EXPECT(both.size() == first.size() + 1))
            BEAST_EXPECT(both.back() == resource::kFeeTrivialPeer);
    }

    // A TMTransaction message carrying `stx`.
    static std::shared_ptr<protocol::TMTransaction>
    txMessage(STTx const& stx)
    {
        Serializer s;
        stx.add(s);
        auto msg = std::make_shared<protocol::TMTransaction>();
        msg->set_status(protocol::tsNEW);
        msg->set_rawtransaction(s.data(), s.size());
        return msg;
    }

    // JtTransaction jobs queued since the application started, from the PerfLog counters.
    static std::uint64_t
    transactionJobs(Env& env)
    {
        auto const jobs = env.app().getPerfLog().countersJson()[jss::job_queue];
        auto const name = JobTypes::name(JtTransaction);
        if (!jobs.isMember(name))
            return 0;
        return std::stoull(jobs[name][jss::queued].asString());
    }

    // Occupies every job queue thread until the returned promise is set, so jobs queued meanwhile
    // wait for it.
    static std::promise<void>
    holdJobQueue(Env& env)
    {
        auto& jobQueue = env.app().getJobQueue();
        auto const threads = jobQueue.getJson()["threads"].asInt();
        std::promise<void> release;
        auto const held = release.get_future().share();
        auto const started = std::make_shared<std::latch>(threads);
        for (int i = 0; i < threads; ++i)
        {
            jobQueue.addJob(JtClient, "HoldJobQueue", [started, held] {
                started->count_down();
                held.wait();
            });
        }
        started->wait();
        return release;
    }

    // How many times each transaction id was sent to `peer`.
    static std::map<uint256, std::size_t>
    relayedIds(CapturePeer const& peer)
    {
        std::map<uint256, std::size_t> out;
        for (auto const& sent : peer.sentTransactions())
        {
            SerialIter sit(makeSlice(sent.rawtransaction()));
            ++out[STTx{sit}.getTransactionID()];
        }
        return out;
    }

    // How many of `txs` were sent to `peer`.
    static std::size_t
    relayedCount(CapturePeer const& peer, std::vector<std::shared_ptr<STTx const>> const& txs)
    {
        auto const ids = relayedIds(peer);
        return std::ranges::count_if(
            txs, [&ids](auto const& tx) { return ids.contains(tx->getTransactionID()); });
    }

    // The counters of the peertx Perf line since the previous take, reset by this read.
    static std::map<std::string, std::uint64_t>
    takePeerTx(Env& env)
    {
        std::map<std::string, std::uint64_t> out;
        std::istringstream in(env.app().getOverlay().peerTxStats().take());
        std::string token;
        while (in >> token)
        {
            auto const eq = token.find('=');
            out[token.substr(0, eq)] = std::stoull(token.substr(eq + 1));
        }
        return out;
    }

    // RcvCheckTxs jobs a check-mode node runs at once at most.
    static constexpr std::uint64_t kMaxDrainJobs = 8;

    // Upper bound on the RcvCheckTxs jobs that check `count` transactions in passes of 256.
    static constexpr std::uint64_t
    drainJobs(std::size_t count)
    {
        return ((count + 255) / 256) + kMaxDrainJobs;
    }

    void
    testCheckDrainBatches()
    {
        testcase("tx_relay check: 1,000 peer transactions are checked in passes of 256");
        constexpr std::size_t kTxs = 1'000;
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        env->app().config().maxTransactions = Config::kMaxJobQueueTx;
        auto const txs = validFlood(*env, kTxs);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        takePeerTx(*env);
        auto const jobsBefore = transactionJobs(*env);

        auto release = holdJobQueue(*env);
        for (auto const& stx : txs)
            from->onMessage(txMessage(*stx));
        release.set_value();
        env->app().getJobQueue().rendezvous();

        auto const jobs = transactionJobs(*env) - jobsBefore;
        BEAST_EXPECTS(jobs <= drainJobs(kTxs), std::to_string(jobs));
        auto const counts = takePeerTx(*env);
        BEAST_EXPECTS(counts.at("queued") == kTxs, std::to_string(counts.at("queued")));
        BEAST_EXPECTS(counts.at("checked") == kTxs, std::to_string(counts.at("checked")));
        BEAST_EXPECTS(relayedCount(*other, txs) == kTxs, std::to_string(relayedCount(*other, txs)));
    }

    // A check-mode hub on [max_transactions] 1000, the rig's setting, Perf lines in `store`.
    std::unique_ptr<Env>
    makeRigHub(std::shared_ptr<PerfLines::Store> const& store)
    {
        auto cfg = envconfig();
        cfg->loadFromString(std::string("[") + Sections::kMaxTransactions + "]\n1000");
        cfg->txRelayMode = TxRelayMode::Check;
        return makeFunded(std::move(cfg), store);
    }

    // RcvCheckTxs jobs queued while `count` peer transactions arrive with the job queue held, and
    // how many of them were then checked and relayed exactly once.
    struct HeldDrain
    {
        std::uint64_t held = 0;
        std::uint64_t jobs = 0;
        std::uint64_t checked = 0;
        std::size_t relayedOnce = 0;
    };

    HeldDrain
    drainHeld(std::size_t count)
    {
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeRigHub(store);
        BEAST_EXPECT(env->app().config().maxTransactions == 1'000);
        auto const txs = validFlood(*env, count);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        takePeerTx(*env);
        auto const jobsBefore = transactionJobs(*env);

        auto release = holdJobQueue(*env);
        for (auto const& stx : txs)
            from->onMessage(txMessage(*stx));
        HeldDrain out;
        out.held = transactionJobs(*env) - jobsBefore;
        release.set_value();
        env->app().getJobQueue().rendezvous();

        out.jobs = transactionJobs(*env) - jobsBefore;
        out.checked = takePeerTx(*env).at("checked");
        auto const relayed = relayedIds(*other);
        out.relayedOnce = std::ranges::count_if(txs, [&relayed](auto const& tx) {
            auto const it = relayed.find(tx->getTransactionID());
            return it != relayed.end() && it->second == 1;
        });
        return out;
    }

    void
    testCheckDrainParallel()
    {
        testcase("tx_relay check: 1,000 queued peer transactions are checked on 8 jobs");
        constexpr std::size_t kTxs = 1'000;
        auto const drain = drainHeld(kTxs);
        BEAST_EXPECTS(drain.held == kMaxDrainJobs, std::to_string(drain.held));
        BEAST_EXPECTS(drain.jobs <= drainJobs(kTxs), std::to_string(drain.jobs));
        BEAST_EXPECTS(drain.checked == kTxs, std::to_string(drain.checked));
        BEAST_EXPECTS(drain.relayedOnce == kTxs, std::to_string(drain.relayedOnce));
    }

    void
    testCheckDrainLight()
    {
        testcase("tx_relay check: 20 queued peer transactions are checked on one job");
        constexpr std::size_t kTxs = 20;
        auto const drain = drainHeld(kTxs);
        BEAST_EXPECTS(drain.held == 1, std::to_string(drain.held));
        BEAST_EXPECTS(drain.checked == kTxs, std::to_string(drain.checked));
        BEAST_EXPECTS(drain.relayedOnce == kTxs, std::to_string(drain.relayedOnce));
    }

    void
    testCheckDrainPeerGone()
    {
        testcase(
            "tx_relay check: a queued transaction from a disconnected peer is dropped uncharged");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store, true);
        Account const alice{"alice"};
        Account const bob{"bob"};
        boost::asio::io_context ioContext;
        auto gone = makeCapturePeer(*env, std::nullopt, {}, &ioContext);
        auto const live = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto const address = gone->getRemoteAddress();
        // Charged kFeeInvalidSignature by its check, were its peer still connected.
        auto const bad =
            badSignatures({env->jt(pay(alice, bob, XRP(1)), Seq(env->seq(alice) + 1)).stx}).front();
        auto const good = env->jt(pay(alice, bob, XRP(1))).stx;
        auto const jobsBefore = transactionJobs(*env);

        auto release = holdJobQueue(*env);
        gone->receive(protocol::mtTRANSACTION, txMessage(*bad));
        live->receive(protocol::mtTRANSACTION, txMessage(*good));
        // Runs the receive charge, which holds the peer until it runs.
        ioContext.poll();
        std::weak_ptr<CapturePeer> const weak = gone;
        gone.reset();
        BEAST_EXPECT(weak.expired());
        release.set_value();
        env->app().getJobQueue().rendezvous();

        auto const jobs = transactionJobs(*env) - jobsBefore;
        BEAST_EXPECTS(jobs == 1, std::to_string(jobs));
        BEAST_EXPECT(relaysOf(*other, good->getTransactionID()).size() == 1);
        BEAST_EXPECT(relaysOf(*other, bad->getTransactionID()).empty());
        BEAST_EXPECT(!any(
            env->app().getHashRouter().getFlags(bad->getTransactionID()) & HashRouterFlags::BAD));
        auto usage = env->app().getResourceManager().newInboundEndpoint(address);
        BEAST_EXPECTS(usage.balance() == 0, std::to_string(usage.balance()));
    }

    void
    testCheckDrainOverflow()
    {
        testcase("tx_relay check: a full check queue drops and counts the overflow as unqueued");
        auto const store = std::make_shared<PerfLines::Store>();
        auto env = makeHub(TxRelayMode::Check, store);
        auto const limit = static_cast<std::size_t>(env->app().config().maxTransactions);
        constexpr std::size_t kOver = 10;
        auto const txs = validFlood(*env, limit + kOver);
        auto const from = makeCapturePeer(*env);
        auto const other = makeCapturePeer(*env);
        auto& overlay = env->app().getOverlay();
        takePeerTx(*env);
        auto const jobsBefore = transactionJobs(*env);
        auto const overflowBefore = overlay.getJqTransOverflow();

        auto release = holdJobQueue(*env);
        for (auto const& stx : txs)
            from->onMessage(txMessage(*stx));
        release.set_value();
        env->app().getJobQueue().rendezvous();

        // Queued while at most `limit` wait, as the job count test admits.
        auto const admitted = limit + 1;
        auto const counts = takePeerTx(*env);
        BEAST_EXPECTS(counts.at("queued") == admitted, std::to_string(counts.at("queued")));
        BEAST_EXPECTS(
            counts.at("unqueued") == txs.size() - admitted, std::to_string(counts.at("unqueued")));
        BEAST_EXPECT(overlay.getJqTransOverflow() - overflowBefore == txs.size() - admitted);
        BEAST_EXPECTS(
            relayedCount(*other, txs) == admitted, std::to_string(relayedCount(*other, txs)));
        auto const jobs = transactionJobs(*env) - jobsBefore;
        BEAST_EXPECTS(jobs <= drainJobs(admitted), std::to_string(jobs));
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
        testCheckModeRelaysWithoutApply();
        testCheckModeRefuses();
        testCheckModeRelaysAhead();
        testApplyModeIsStock();
        testCheckModeCachesChecked();
        testCheckModeRefusedNotCached();
        testSeqBoundRefusesSameSequence();
        testSeqBoundReplaces();
        testSeqBoundExpires();
        testSeqBoundPerAccount();
        testSeqBoundTotal();
        testSeqBoundRefusedPeers();
        testSeqBoundCharges();
        testSeqBoundApplyMode();
        testSubmitCheckRelaysWithoutApply();
        testSubmitCheckRefuses();
        testSubmitCheckSameSequence();
        testSubmitApplyIsStock();
        testSubmitCheckFailHard();
        testFreeValidFlood(true);
        testFreeValidFlood(false);
        testFreeValidChargesRefused();
        testFreeValidChargesDuplicate();
        testCheckDrainBatches();
        testCheckDrainParallel();
        testCheckDrainLight();
        testCheckDrainPeerGone();
        testCheckDrainOverflow();
    }
};

BEAST_DEFINE_TESTSUITE(TMTransaction, overlay, xrpl);

}  // namespace xrpl::test
