#include <test/app/AcquireTestHelpers.h>
#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/ledger/InboundTransactions.h>
#include <xrpld/app/ledger/LedgerNodeHelpers.h>
#include <xrpld/app/ledger/detail/TransactionAcquire.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/PeerSet.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapAddNode.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapNodeID.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <xrpl.pb.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * An acquisition that exposes state its bases keep protected.
 */
struct TestableTransactionAcquire final : TransactionAcquire
{
    using TransactionAcquire::TransactionAcquire;

    /**
     * Whether the set being acquired is still structurally coherent.
     *
     * @return Whether the map is still valid.
     */
    [[nodiscard]] bool
    isMapValid() const
    {
        // Under the lock: a batch on another thread can reach the verdict.
        ScopedLockType const sl(mtx_);
        return map_->isValid();
    }

    /**
     * Whether a batch has advanced the set since the flag was last cleared.
     *
     * @return Whether progress has been recorded.
     */
    [[nodiscard]] bool
    madeProgress() const
    {
        // Under the lock: a timer tick clears the flag on a job thread.
        ScopedLockType const sl(mtx_);
        return progress_;
    }

    /**
     * Forget any recorded progress.
     */
    void
    clearProgress()
    {
        ScopedLockType const sl(mtx_);
        progress_ = false;
    }
};

/**
 * A peer holding a set, which answers a TMGetLedger with the reply its own
 * PeerImp::processLedgerRequest builds.
 */
class TxSetSourcePeer final : public CapturePeer
{
public:
    using CapturePeer::CapturePeer;

    /**
     * Answer a request the way the RcvGetLedger job does, on this thread.
     *
     * @param request The request to answer.
     * @return The reply, or nullopt if the request held a malformed node id or
     *         no reply was sent.
     */
    [[nodiscard]] std::optional<protocol::TMLedgerData>
    answer(std::shared_ptr<protocol::TMGetLedger> const& request)
    {
        std::vector<SHAMapNodeID> nodeIDs;
        nodeIDs.reserve(request->nodeids_size());
        for (auto const& raw : request->nodeids())
        {
            auto nodeID = deserializeSHAMapNodeID(raw);
            if (!nodeID)
                return std::nullopt;
            nodeIDs.push_back(*nodeID);
        }

        auto const sentBefore = sent().size();
        processLedgerRequest(request, std::move(nodeIDs));
        if (sent().size() == sentBefore)
            return std::nullopt;

        // Message header: 4 bytes of size and flags, then 2 bytes of message type.
        constexpr std::size_t kHeaderBytes = 6;
        auto const& buffer = sent().back()->getBuffer(compression::Compressed::Off);
        protocol::TMLedgerData reply;
        if (buffer.size() <= kHeaderBytes ||
            !reply.ParseFromArray(
                buffer.data() + kHeaderBytes, static_cast<int>(buffer.size() - kHeaderBytes)))
            return std::nullopt;
        return reply;
    }
};

/**
 * A peer set with one peer, which queues every TMGetLedger an acquisition sends
 * so the test answers them one at a time, in order.
 */
class CapturingPeerSet final : public PeerSet
{
public:
    /**
     * @param peer The one peer addPeers() offers.
     */
    explicit CapturingPeerSet(std::shared_ptr<Peer> peer) : peer_(std::move(peer))
    {
    }

    void
    addPeers(
        std::size_t,
        std::function<bool(std::shared_ptr<Peer> const&)> hasItem,
        std::function<void(std::shared_ptr<Peer> const&)> onPeerAdded) override
    {
        bool added = false;
        {
            std::scoped_lock const lock(mutex_);
            // Offered once, as the real peer set adds a peer once by id.
            if (peerIds_.empty() && hasItem(peer_))
            {
                peerIds_.insert(peer_->id());
                added = true;
            }
        }

        // Outside the lock: onPeerAdded() reenters this object through sendRequest().
        if (added)
            onPeerAdded(peer_);
    }

    void
    sendRequest(
        ::google::protobuf::Message const& message,
        protocol::MessageType type,
        std::shared_ptr<Peer> const&) override
    {
        if (type != protocol::mtGET_LEDGER)
            return;

        auto request = std::make_shared<protocol::TMGetLedger>();
        request->CopyFrom(message);

        std::scoped_lock const lock(mutex_);
        pending_.push_back(std::move(request));
    }

    [[nodiscard]] std::set<Peer::ID> const&
    getPeerIds() const override
    {
        return peerIds_;
    }

    /**
     * @return The oldest request not yet taken, or null if there is none.
     */
    [[nodiscard]] std::shared_ptr<protocol::TMGetLedger>
    next()
    {
        std::scoped_lock const lock(mutex_);
        if (pending_.empty())
            return nullptr;
        auto request = std::move(pending_.front());
        pending_.pop_front();
        return request;
    }

private:
    std::shared_ptr<Peer> const peer_;

    mutable std::mutex mutex_;
    std::set<Peer::ID> peerIds_;
    std::deque<std::shared_ptr<protocol::TMGetLedger>> pending_;
};

struct TransactionAcquire_test : public beast::unit_test::Suite
{
    /**
     * A retry interval short enough that a whole timeout chain costs a fraction
     * of a second.
     *
     * TimeoutCounter refuses anything at or below 10ms. At this interval the
     * window between the first retry (four timeouts in) and giving up (twenty)
     * is still a third of a second, which is what the one case that watches
     * both needs.
     */
    static constexpr auto kFastRetry = std::chrono::milliseconds{20};

    /**
     * A seed no other chain in this suite has used.
     *
     * The Env below is shared, and ConsensusTransSetSF::gotNode() puts
     * every node it accepts into the application-wide NodeCache while
     * InboundTransactions keys its acquisitions by set hash. A fresh seed
     * per chain gives every chain distinct hashes, so each case resolves
     * and revives only its own.
     *
     * @return The seed.
     */
    [[nodiscard]] unsigned int
    nextSeed()
    {
        return ++seed_;
    }

    /**
     * Whether takeNodes() declined to look at the data at all.
     *
     * TimeoutCounter::complete_ and failed_ are both protected, so this
     * stands in for either: a done acquisition returns a verdict with every
     * count at zero.
     *
     * @param san The verdict a takeNodes() call returned.
     * @return Whether that verdict shows the data was never looked at.
     */
    static bool
    wasIgnored(SHAMapAddNode const& san)
    {
        return tallyIs(san, 0, 0, 0);
    }

    /**
     * Wait for a finished set to reach InboundTransactions.
     *
     * done() hands the map over through a job, so a delivered set is what
     * separates completion from a stop.
     *
     * @param env The environment whose InboundTransactions to watch.
     * @param setHash The set to wait for.
     * @return The delivered map, or nullptr if none arrived.
     */
    [[nodiscard]] static std::shared_ptr<SHAMap>
    waitForDeliveredSet(jtx::Env& env, UInt256 const& setHash)
    {
        auto& inbound = env.app().getInboundTransactions();

        // acquire=false keeps this to a lookup rather than registering an acquisition. The job is
        // queued before takeNodes() returns, so a few seconds is a generous deadline.
        std::shared_ptr<SHAMap> delivered;
        if (!waitFor(
                [&] { return (delivered = inbound.getSet(setHash, false)) != nullptr; },
                std::chrono::seconds{5}))
            return nullptr;
        return delivered;
    }

    /**
     * A chain ending in a leaf completes the acquisition, which stops the
     * asking and hands the map to InboundTransactions. Later replies for it
     * are then left alone.
     *
     * @param env The environment to run in.
     */
    void
    testHappyPathCompletesAcquisition(jtx::Env& env)
    {
        testcase("A chain ending in a leaf completes the acquire");

        auto const chain = DeepChain::toLeaf(3, nextSeed());

        auto peerSet = std::make_unique<RequestCountingPeerSet>();
        auto const* const peerSetPtr = peerSet.get();

        UInt256 const setHash = chain.rootHash.asUInt256();
        auto const acquire =
            std::make_shared<TransactionAcquire>(env.app(), setHash, std::move(peerSet));
        auto const peer = std::make_shared<ChargeRecordingPeer>();

        // The root alone leaves the set incomplete, so accepting it asks for the level below.
        auto const rootResult = acquire->takeNodes({{SHAMapNodeID{}, chain.nodeAt(0)}}, peer);
        BEAST_EXPECT(rootResult.isUseful());
        int const requestsWhileIncomplete = peerSetPtr->requests();
        BEAST_EXPECT(requestsWhileIncomplete > 0);

        // The rest of the chain, ending in the leaf.
        auto const result = acquire->takeNodes(chain.nodesBelowRoot(), peer);
        BEAST_EXPECT(result.isUseful());
        BEAST_EXPECT(!result.isInvalid());

        // The request count holds steady, so the asking has stopped.
        BEAST_EXPECT(peerSetPtr->requests() == requestsWhileIncomplete);

        auto const delivered = waitForDeliveredSet(env, setHash);
        BEAST_EXPECT(delivered != nullptr);
        if (delivered)
        {
            BEAST_EXPECT(delivered->getHash() == chain.rootHash);
            BEAST_EXPECT(delivered->isValid());
        }

        // A reply arriving after the set is finished is left alone, and the asking stays stopped.
        // init() stayed uncalled, so the set above is what settled the acquisition.
        BEAST_EXPECT(wasIgnored(acquire->takeNodes({{SHAMapNodeID{}, chain.nodeAt(0)}}, peer)));
        BEAST_EXPECT(peerSetPtr->requests() == requestsWhileIncomplete);
    }

    /**
     * Two peers each answering with a different missing piece are both accepted
     * without penalty, and the set completes from their combined replies.
     *
     * Driven through InboundTransactions::gotData(), so the leaf goes over the
     * real dispatch, which derives a leaf's position from its own key.
     *
     * @param env The environment to run in.
     */
    void
    testTwoPeersEachSupplyPartOfTheSet(jtx::Env& env)
    {
        testcase("Two peers each supplying part of a set are both accepted without penalty");

        auto const chain = DeepChain::toLeaf(3, nextSeed());
        auto& inbound = env.app().getInboundTransactions();

        // acquire=true registers the TransactionAcquire that gotData() looks up by hash.
        UInt256 const setHash = chain.rootHash.asUInt256();
        BEAST_EXPECT(inbound.getSet(setHash, true) == nullptr);

        // The first peer answers with the root only.
        auto const peerA = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, peerA, packetFor(chain, {{SHAMapNodeID{}, chain.nodeAt(0)}}));
        BEAST_EXPECT(peerA->charges().empty());

        // The second answers with everything the first left out, and finishes the set.
        auto const peerB = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, peerB, packetFor(chain, chain.nodesBelowRoot()));
        BEAST_EXPECT(peerB->charges().empty());

        auto const delivered = waitForDeliveredSet(env, setHash);
        BEAST_EXPECT(delivered != nullptr);
        if (delivered)
            BEAST_EXPECT(delivered->getHash() == chain.rootHash);
    }

    /**
     * A root that does not hash to the set we asked for is a plain mismatch,
     * and has to leave the acquisition able to try another peer.
     *
     * @param env The environment to run in.
     */
    void
    testBadRootKeepsAcquireAlive(jtx::Env& env)
    {
        testcase("A mismatched root leaves the acquire recoverable");

        DeepChain const chain{nextSeed()};

        // Acquire an unrelated hash, so the chain's root cannot match it.
        auto const acquire = std::make_shared<TestableTransactionAcquire>(
            env.app(), UInt256{42}, std::make_unique<RequestCountingPeerSet>());
        auto const peer = std::make_shared<ChargeRecordingPeer>();

        auto const result = acquire->takeNodes({{SHAMapNodeID{}, chain.nodeAt(0)}}, peer);
        BEAST_EXPECTS(tallyIs(result, 0, 1, 0), result.get());

        // A mismatched root tells the acquisition only that this peer's answer is wrong, so the
        // map keeps its state.
        BEAST_EXPECT(acquire->isMapValid());

        // Still alive: the next packet is examined rather than waved through.
        BEAST_EXPECT(!wasIgnored(acquire->takeNodes({{SHAMapNodeID{}, chain.nodeAt(0)}}, peer)));
    }

    /**
     * A second reply carrying a root we already have must stay free.
     *
     * This is what an honest second responder to the initial fan-out sends:
     * trigger() broadcasts to every tracked peer, so several answer the same
     * request and all but the first carry data the map already holds, so they
     * go uncharged.
     *
     * Covers the root specifically, which takeNodes() short-circuits on
     * haveRoot_ without consulting the map. A repeated non-root node takes the
     * other route, through addKnownNode() - see
     * testDuplicateNonRootReplyIsFree().
     *
     * @param env The environment to run in.
     */
    void
    testDuplicateRootReplyIsFree(jtx::Env& env)
    {
        testcase("A reply of a root we already have is free");

        DeepChain const chain{nextSeed()};
        auto& inbound = env.app().getInboundTransactions();

        // acquire=true registers the TransactionAcquire that gotData() looks up by hash.
        UInt256 const setHash = chain.rootHash.asUInt256();
        BEAST_EXPECT(inbound.getSet(setHash, true) == nullptr);

        auto const rootPacket = packetFor(chain, {{SHAMapNodeID{}, chain.nodeAt(0)}});

        // The first responder supplies the root, which is genuinely useful.
        auto const firstPeer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, firstPeer, rootPacket);
        BEAST_EXPECT(firstPeer->charges().empty());

        // The second sends the same root. It answered what we asked, so it goes uncharged.
        auto const secondPeer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, secondPeer, rootPacket);
        BEAST_EXPECT(secondPeer->charges().empty());
    }

    /**
     * A repeated non-root node stays free too.
     *
     * The counterpart to testDuplicateRootReplyIsFree(), covering the route
     * that consults the map: addKnownNode() reports a node it already holds as
     * a duplicate, which isGood() counts as success.
     *
     * @param env The environment to run in.
     */
    void
    testDuplicateNonRootReplyIsFree(jtx::Env& env)
    {
        testcase("A repeated non-root node is free");

        auto const chain = DeepChain::toLeaf(3, nextSeed());
        auto& inbound = env.app().getInboundTransactions();

        UInt256 const setHash = chain.rootHash.asUInt256();
        BEAST_EXPECT(inbound.getSet(setHash, true) == nullptr);

        auto const rootPeer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, rootPeer, packetFor(chain, {{SHAMapNodeID{}, chain.nodeAt(0)}}));
        BEAST_EXPECT(rootPeer->charges().empty());

        // Depth 1 alone, so the set stays incomplete and the acquisition keeps examining data
        // rather than waving the second copy through as a late reply.
        auto const level1 = packetFor(chain, {{chain.idAt(1), chain.nodeAt(1)}});

        auto const firstPeer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, firstPeer, level1);
        BEAST_EXPECT(firstPeer->charges().empty());

        auto const secondPeer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, secondPeer, level1);
        BEAST_EXPECT(secondPeer->charges().empty());
    }

    /**
     * A reply whose node data cannot be deserialized is charged for.
     *
     * gotData() rejects the packet before the acquisition is handed
     * anything, so this pins the charge on the dispatch layer rather than
     * on takeNodes(). It also gives this suite's "was not charged"
     * assertions their teeth: a harness that recorded no charge at all
     * would satisfy all of them and fail only here.
     *
     * @param env The environment to run in.
     */
    void
    testUndeserializableNodeIsCharged(jtx::Env& env)
    {
        testcase("A reply with undeserializable node data is charged");

        DeepChain const chain{nextSeed()};
        auto& inbound = env.app().getInboundTransactions();

        UInt256 const setHash = chain.rootHash.asUInt256();
        BEAST_EXPECT(inbound.getSet(setHash, true) == nullptr);

        // getTreeNode() rejects this before the acquisition is handed anything.
        auto const packet = std::make_shared<protocol::TMLedgerData>();
        packet->set_ledgerhash(setHash.data(), UInt256::size());
        packet->set_ledgerseq(0);
        packet->set_type(protocol::liTS_CANDIDATE);

        auto* const node = packet->add_nodes();
        node->set_nodedata("\xff", 1);
        node->set_id(SHAMapNodeID{}.getRawString());

        auto const peer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, peer, packet);

        BEAST_EXPECT(peer->charges() == std::vector{resource::kFeeInvalidData});
    }

    /**
     * A well-formed reply whose root hashes to a different set is charged for.
     *
     * The counterpart to testUndeserializableNodeIsCharged(), which gotData()
     * rejects before the acquisition sees it. This reply deserializes cleanly
     * and reaches takeNodes(), whose invalid verdict gotData() turns into the
     * charge. testBadRootKeepsAcquireAlive() reads that verdict directly, so
     * this is the case that pins the charge made from it.
     *
     * @param env The environment to run in.
     */
    void
    testMismatchedRootThroughGotDataIsCharged(jtx::Env& env)
    {
        testcase("A well-formed reply with a mismatched root is charged");

        // The set being acquired, and an unrelated chain whose root cannot hash to it.
        DeepChain const chain{nextSeed()};
        DeepChain const stranger{nextSeed()};
        auto& inbound = env.app().getInboundTransactions();

        // acquire=true registers the TransactionAcquire that gotData() looks up by hash.
        UInt256 const setHash = chain.rootHash.asUInt256();
        BEAST_EXPECT(inbound.getSet(setHash, true) == nullptr);

        // The reply names the set we asked for, but carries the stranger's root.
        auto const packet = packetFor(
            stranger, {{SHAMapNodeID{}, stranger.nodeAt(0)}}, protocol::liTS_CANDIDATE, setHash);

        auto const peer = std::make_shared<ChargeRecordingPeer>();
        inbound.gotData(setHash, peer, packet);

        BEAST_EXPECT(peer->charges() == std::vector{resource::kFeeInvalidData});
    }

    /**
     * init() passes hasTxSet() to addPeers() as its candidate filter.
     *
     * init() hands addPeers() hasTxSet(hash_) as its hasItem callback and
     * trigger() as its onPeerAdded callback. The harness selects on that
     * callback while the real peer set only scores with it, so this pins which
     * callbacks the acquisition supplies, not how many peers production asks.
     *
     * @param env The environment to run in.
     */
    void
    testInitFiltersCandidatesByHasTxSet(jtx::Env& env)
    {
        testcase("init() passes hasTxSet as its candidate filter");

        DeepChain const chain{nextSeed()};

        // Ordered with the useless peer first, so a filter that is ignored altogether shows up as
        // the wrong peer being asked rather than as one extra request.
        auto const withoutSet = std::make_shared<ChargeRecordingPeer>(false);
        auto const withSet = std::make_shared<ChargeRecordingPeer>(true);

        auto peerSet = std::make_unique<RequestCountingPeerSet>(
            std::vector<std::shared_ptr<Peer>>{withoutSet, withSet});
        auto const* const peerSetPtr = peerSet.get();

        auto const acquire = std::make_shared<TransactionAcquire>(
            env.app(), chain.rootHash.asUInt256(), std::move(peerSet));

        static constexpr int kStartPeers = 2;
        acquire->init(kStartPeers);

        // Stop the retry loop, which keeps offering the same candidates while the acquisition runs.
        acquire->cancel();

        BEAST_EXPECT(peerSetPtr->firstLimit() == kStartPeers);
        BEAST_EXPECT(peerSetPtr->addedPeers() == std::set<Peer::ID>{withSet->id()});

        // The peer that was added is also asked, rather than merely tracked.
        BEAST_EXPECT(peerSetPtr->requests() >= 1);
    }

    /**
     * The retry timer broadcasts with no peer of its own, then gives up on
     * its own.
     *
     * The only case that reaches onTimer(). Pins the two behaviors, not the
     * thresholds they trip at: bounding those means asserting on wall clock.
     * The broadcast count is read after the give-up, which the failed_ guard
     * in trigger() makes safe.
     *
     * The acquisition tracks no peer, so the broadcast this case counts reaches
     * nobody in production either. What is pinned is that onTimer() issues it.
     *
     * @param env The environment to run in.
     */
    void
    testTimerBroadcastsThenGivesUp(jtx::Env& env)
    {
        testcase("The retry timer broadcasts, then gives up");

        DeepChain const chain{nextSeed()};

        auto peerSet = std::make_unique<RequestCountingPeerSet>();
        auto const* const peerSetPtr = peerSet.get();

        // An unrelated hash, so the probe below is always rejected.
        auto const acquire = std::make_shared<TransactionAcquire>(
            env.app(), UInt256{42}, std::move(peerSet), kFastRetry);

        // No candidates, so nothing goes out until onTimer() decides to broadcast.
        acquire->init(1);
        BEAST_EXPECT(peerSetPtr->requests() == 0);

        // A root that cannot hash to this acquisition's set is rejected without recording progress,
        // so polling with it does not postpone the timeout. A fresh peer each time keeps the
        // rejections from piling up on one.
        auto const probe = [&] {
            return wasIgnored(acquire->takeNodes(
                {{SHAMapNodeID{}, chain.nodeAt(0)}}, std::make_shared<ChargeRecordingPeer>()));
        };

        // kNormTimeouts (4) intervals in, onTimer() broadcasts with no peer of its own to ask. Past
        // kMaxTimeouts (20) it fails itself, and stops examining data.
        BEAST_EXPECT(waitFor(probe));

        // Read as a broadcast rather than as a request, since a request here would mean a peer was
        // named. Reading it after the failure is safe. trigger() returns before sending once
        // failed_ is set, and both run under the acquisition's mutex, so any counted broadcast
        // went out while the acquisition was still alive.
        BEAST_EXPECT(peerSetPtr->broadcasts() > 0);
    }

    /**
     * A transaction set of the given size, with leaves small enough that
     * ConsensusTransSetSF::gotNode() does not parse them as transactions.
     *
     * @param env The environment whose node family backs the set.
     * @param count How many leaves the set holds.
     * @param seed Varies every leaf, so no other set in the suite shares one.
     * @return The set, immutable.
     */
    [[nodiscard]] std::shared_ptr<SHAMap>
    makeTxSet(jtx::Env& env, std::uint32_t count, unsigned int seed)
    {
        auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
        for (std::uint32_t i = 0; i < count; ++i)
        {
            // DeepChain::kLeafItemBytes of payload, which AcquireTestHelpers.h keeps below the
            // parse floor.
            Serializer payload;
            payload.add32(seed);
            payload.add32(i);
            payload.add32(0);
            set->addItem(
                SHAMapNodeType::TnTransactionNm,
                makeShamapitem(
                    sha512Half(HashPrefix::TransactionId, payload.slice()), payload.slice()));
        }
        BEAST_EXPECT(set->setImmutable());
        return set;
    }

    /**
     * @param map The map to read.
     * @return Every leaf's key and contents.
     */
    [[nodiscard]] static std::map<UInt256, Blob>
    leavesOf(SHAMap const& map)
    {
        std::map<UInt256, Blob> leaves;
        map.visitLeaves([&](auto const& item) {
            leaves.emplace(item->key(), Blob(item->slice().begin(), item->slice().end()));
        });
        return leaves;
    }

    /**
     * Acquire a set from a source peer with nothing cached, answering each
     * request before the next goes out, and check the acquired set equals the
     * source.
     *
     * @param requestNodes The [overlay] txset_request_nodes the acquiring node
     *        runs with.
     * @param source The peer holding the set.
     * @param sourceSet The set it holds.
     * @return How many node requests followed the root request.
     */
    int
    countRequestsToAcquire(
        std::size_t requestNodes,
        TxSetSourcePeer& source,
        SHAMap const& sourceSet)
    {
        // A fresh node, so its TempNodeCache and master transaction cache hold none of the set.
        jtx::Env env{*this, jtx::envconfig([requestNodes](std::unique_ptr<Config> cfg) {
                         cfg->overlayTxSetRequestNodes = requestNodes;
                         return cfg;
                     })};

        UInt256 const setHash = sourceSet.getHash().asUInt256();
        auto const asker = std::make_shared<ChargeRecordingPeer>();
        auto peerSet = std::make_unique<CapturingPeerSet>(asker);
        auto* const peerSetPtr = peerSet.get();

        // A retry interval past the whole exchange, so only replies drive the requests.
        auto const acquire = std::make_shared<TransactionAcquire>(
            env.app(), setHash, std::move(peerSet), std::chrono::seconds{20});
        acquire->init(1);

        // Bounds the loop if the acquisition never completes.
        static constexpr int kMaxRequests = 100;
        int requests = 0;
        while (auto const request = peerSetPtr->next())
        {
            if (requests == 0)
            {
                BEAST_EXPECT(request->nodeids_size() == 1);
                BEAST_EXPECT(request->nodeids(0) == SHAMapNodeID{}.getRawString());
            }
            if (!BEAST_EXPECT(++requests <= kMaxRequests))
                break;

            auto const reply = source.answer(request);
            BEAST_EXPECT(reply.has_value());
            if (!reply.has_value())
                break;

            std::vector<std::pair<SHAMapNodeID, SHAMapTreeNodePtr>> data;
            data.reserve(reply->nodes_size());
            for (auto const& ledgerNode : reply->nodes())
            {
                auto treeNode = getTreeNode(ledgerNode.nodedata());
                if (!BEAST_EXPECT(treeNode))
                    return requests;
                auto const nodeID = getSHAMapNodeID(ledgerNode, *treeNode);
                BEAST_EXPECT(nodeID.has_value());
                if (!nodeID.has_value())
                    return requests;
                data.emplace_back(*nodeID, std::move(treeNode));
            }
            BEAST_EXPECT(acquire->takeNodes(std::move(data), asker).isUseful());
        }

        auto const delivered = waitForDeliveredSet(env, setHash);
        if (BEAST_EXPECT(delivered))
        {
            BEAST_EXPECT(delivered->getHash() == sourceSet.getHash());
            BEAST_EXPECT(leavesOf(*delivered) == leavesOf(sourceSet));
        }

        return requests - 1;
    }

    /**
     * A node acquiring a 5,000-transaction set it has none of asks for
     * [overlay] txset_request_nodes missing nodes per request, and a source
     * peer answers each in one reply.
     */
    void
    testRequestNodesBoundRoundTrips()
    {
        static constexpr std::uint32_t kSetSize = 5'000;

        jtx::Env sourceEnv{*this};
        auto const sourceSet = makeTxSet(sourceEnv, kSetSize, nextSeed());
        BEAST_EXPECT(leavesOf(*sourceSet).size() == kSetSize);
        sourceEnv.app().getInboundTransactions().giveSet(
            sourceSet->getHash().asUInt256(), sourceSet, false);
        auto const source = makeCapturePeer<TxSetSourcePeer>(sourceEnv);

        testcase("A 5,000-transaction set at 8192 nodes per request");
        auto const wide = countRequestsToAcquire(8192, *source, *sourceSet);
        log << "requests after the root at 8192: " << wide << std::endl;
        BEAST_EXPECTS(wide >= 1 && wide <= 2, std::to_string(wide));

        testcase("A 5,000-transaction set at 256 nodes per request");
        auto const narrow = countRequestsToAcquire(256, *source, *sourceSet);
        log << "requests after the root at 256: " << narrow << std::endl;
        BEAST_EXPECTS(narrow > 10, std::to_string(narrow));
    }

    void
    run() override
    {
        // One Env for the suite, which is safe only because every chain is seeded through
        // nextSeed(): cases sharing an Env share a NodeCache, so they must not share a hash.
        jtx::Env env{*this};

        testHappyPathCompletesAcquisition(env);
        testTwoPeersEachSupplyPartOfTheSet(env);
        testBadRootKeepsAcquireAlive(env);
        testDuplicateRootReplyIsFree(env);
        testDuplicateNonRootReplyIsFree(env);
        testUndeserializableNodeIsCharged(env);
        testMismatchedRootThroughGotDataIsCharged(env);
        testInitFiltersCandidatesByHasTxSet(env);
        testRequestNodesBoundRoundTrips();

        // Last: the only case that waits out a whole timeout chain.
        testTimerBroadcastsThenGivesUp(env);
    }

private:
    unsigned int seed_{0};
};

BEAST_DEFINE_TESTSUITE(TransactionAcquire, app, xrpl);

}  // namespace xrpl::test
