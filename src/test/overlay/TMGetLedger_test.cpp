#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/memo.h>
#include <test/jtx/noop.h>
#include <test/overlay/CapturePeer.h>
#include <tests/libxrpl/shamap/PartialStore.h>

#include <xrpld/app/ledger/InboundTransactions.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/detail/Tuning.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/shamap/Family.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapNodeID.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <xrpl.pb.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

using namespace jtx;

class TMGetLedger_test : public beast::unit_test::Suite
{
    /**
     * Calls the JtLedgerReq-dispatched processor synchronously, so the reply is
     * visible through `lastSent()`.
     */
    class GetLedgerPeer : public CapturePeer
    {
    public:
        using CapturePeer::CapturePeer;

        void
        runProcessLedgerRequest(
            std::shared_ptr<protocol::TMGetLedger> const& m,
            std::vector<SHAMapNodeID> nodeIDs)
        {
            processLedgerRequest(m, std::move(nodeIDs));
        }
    };

    /**
     * @brief Run a ledger request and parse the reply that the peer sent.
     *
     * @param peer The peer that receives the request.
     * @param request The request.
     * @param nodeIDs The positions of the nodes asked for.
     * @return The reply, or nullopt if the peer did not send exactly one
     *         message or the message is not a TMLedgerData.
     */
    static std::optional<protocol::TMLedgerData>
    replyTo(
        GetLedgerPeer& peer,
        std::shared_ptr<protocol::TMGetLedger> const& request,
        std::vector<SHAMapNodeID> nodeIDs)
    {
        // The message header: 4 bytes for the size and 2 for the type.
        static constexpr auto kHeaderBytes = 6uz;

        auto const sentBefore = peer.sent().size();
        peer.runProcessLedgerRequest(request, std::move(nodeIDs));
        if (peer.sent().size() != sentBefore + 1)
            return std::nullopt;

        auto const& buffer = peer.lastSent()->getBuffer(compression::Compressed::Off);
        protocol::TMLedgerData reply;
        if (buffer.size() <= kHeaderBytes ||
            !reply.ParseFromArray(
                buffer.data() + kHeaderBytes, static_cast<int>(buffer.size() - kHeaderBytes)))
            return std::nullopt;
        return reply;
    }

    /**
     * @brief Count the nodes of a reply.
     *
     * @param reply The reply.
     * @return How many nodes the reply holds.
     */
    static std::size_t
    nodeCount(protocol::TMLedgerData const& reply)
    {
        return static_cast<std::size_t>(reply.nodes_size());
    }

    /**
     * @brief Add the sizes of the node data of a reply.
     *
     * @param reply The reply.
     * @return The bytes of node data in the reply.
     */
    static std::size_t
    nodeBytes(protocol::TMLedgerData const& reply)
    {
        auto bytes = 0uz;
        for (auto const& node : reply.nodes())
            bytes += node.nodedata().size();
        return bytes;
    }

    /**
     * @brief Copy bytes to the form that a protocol message holds them in.
     *
     * @param blob The bytes.
     * @return The bytes as a string.
     */
    static std::string
    strOf(Blob const& blob)
    {
        return std::string{blob.begin(), blob.end()};
    }

    // Build a well-formed TMGetLedger node request carrying `numNodeIds` node
    // IDs.
    static std::shared_ptr<protocol::TMGetLedger>
    createRequest(std::size_t const numNodeIds)
    {
        auto request = std::make_shared<protocol::TMGetLedger>();
        request->set_itype(protocol::liTX_NODE);

        // A UInt256-sized ledger hash, as a well-formed request carries.
        UInt256 const ledgerHash{1};
        request->set_ledgerhash(ledgerHash.data(), ledgerHash.size());

        // Valid, deserializable SHAMap node IDs.
        auto const rootNodeId = SHAMapNodeID{}.getRawString();
        for (std::size_t i = 0; i < numNodeIds; ++i)
        {
            request->add_nodeids(rootNodeId);
        }

        return request;
    }

    void
    testNodeIdCountAccepted(std::size_t const numNodeIds, bool const expectRejected)
    {
        testcase("Node ID Count Accepted");

        Env env{*this};

        auto const peer = makeCapturePeer(env);
        peer->onMessage(createRequest(numNodeIds));

        // A request outside the accepted node-ID count is charged kFeeInvalidData; one inside
        // it is not. The JobQueue handler may run concurrently and update the fee in the
        // accepted case.
        BEAST_EXPECT(
            expectRejected ? (peer->feeCharge() == resource::kFeeInvalidData)
                           : !(peer->feeCharge() == resource::kFeeInvalidData));
    }

    void
    testProcessLedgerRequestNodeCount(std::size_t const numNodeIds)
    {
        testcase("Process Ledger Request Node Count");

        Env env{*this};
        env.close();

        auto const peer = makeCapturePeer<GetLedgerPeer>(env);

        // Ask for the account-state root node of the closed ledger.
        auto const request = createRequest(numNodeIds);
        request->clear_ledgerhash();
        request->set_itype(protocol::liAS_NODE);
        request->set_ltype(protocol::ltCLOSED);

        auto const reply = replyTo(*peer, request, std::vector<SHAMapNodeID>(numNodeIds));
        if (!reply)
        {
            fail("The peer sent no reply");
            return;
        }

        BEAST_EXPECT(reply->type() == protocol::liAS_NODE);
        BEAST_EXPECT(reply->nodes_size() > 0);
        BEAST_EXPECT(reply->nodes_size() <= static_cast<std::size_t>(tuning::kHardMaxReplyNodes));
    }

    /**
     * @brief Check that the node cap between requested nodes is the soft cap.
     *
     * The request names the root of the state map many times, and each walk
     * adds the same nodes. The reply takes no further requested node once it
     * holds kSoftMaxReplyNodes, and the walk that reaches that count runs to
     * its end, so the reply holds the smallest whole number of walks that is
     * at or above the soft cap. One sink counts the nodes of all requested
     * nodes: a count for each requested node would never reach the cap.
     */
    void
    testSoftNodeCapBetweenRequestedNodes()
    {
        testcase("Soft Node Cap Between Requested Nodes");

        static constexpr auto kSoft = static_cast<std::size_t>(tuning::kSoftMaxReplyNodes);
        static constexpr auto kHard = static_cast<std::size_t>(tuning::kHardMaxReplyNodes);
        // How many accounts the test may add to get a walk that does not divide the soft cap.
        static constexpr auto kMaxAccounts = 8uz;

        Env env{*this};
        env.close();

        auto const peer = makeCapturePeer<GetLedgerPeer>(env);
        auto const ask = [&](std::size_t numNodeIds) {
            auto const request = createRequest(numNodeIds);
            request->clear_ledgerhash();
            request->set_itype(protocol::liAS_NODE);
            request->set_ltype(protocol::ltCLOSED);
            return replyTo(*peer, request, std::vector<SHAMapNodeID>(numNodeIds));
        };

        // The reply to one requested node gives the nodes of one walk. If a whole number of
        // walks ends exactly on the soft cap, no walk goes past it, so the state map gets one
        // more account until that is not so.
        auto one = ask(1);
        for (auto i = 0uz; one && ((kSoft % nodeCount(*one)) == 0) && (i < kMaxAccounts); ++i)
        {
            env.fund(XRP(1000), Account{"account" + std::to_string(i)});
            env.close();
            one = ask(1);
        }
        if (!one)
        {
            fail("The peer sent no reply");
            return;
        }

        auto const perWalk = nodeCount(*one);
        auto const walks = (kSoft + perWalk - 1) / perWalk;
        auto const expected = walks * perWalk;
        BEAST_EXPECT(perWalk > 1);
        BEAST_EXPECT(expected > kSoft);
        BEAST_EXPECT(expected < kHard);
        // The byte cap does not stop this reply.
        BEAST_EXPECT(walks * nodeBytes(*one) < tuning::kSoftMaxReplyBytes);

        auto const reply = ask(kHard);
        if (!reply)
        {
            fail("The peer sent no reply");
            return;
        }
        BEAST_EXPECT(nodeCount(*reply) == expected);
        BEAST_EXPECT(nodeBytes(*reply) == walks * nodeBytes(*one));
    }

    /**
     * @brief Check that one byte budget covers all requested nodes of a reply.
     *
     * The request names the root of a transaction map with large transactions
     * many times. The reply stops at the node whose data reaches
     * kSoftMaxReplyBytes, in the middle of a walk and far below the node caps,
     * and no later requested node adds a node. A budget for each requested
     * node would never be spent, because one walk is far below the byte cap.
     */
    void
    testOneByteBudgetForAllRequestedNodes()
    {
        testcase("One Byte Budget For All Requested Nodes");

        static constexpr auto kSoft = static_cast<std::size_t>(tuning::kSoftMaxReplyNodes);
        static constexpr auto kTxCount = 20uz;
        // Close to the largest memo that a transaction may carry.
        static constexpr auto kMemoBytes = 1000uz;

        Env env{*this};
        Account const alice{"alice"};
        env.fund(XRP(100000), alice);
        env.close();
        // Each transaction carries a large memo and sets the largest domain, which its metadata
        // also holds, so that the average node of the map is larger than the byte cap divided by
        // the soft node cap.
        auto tx = noop(alice);
        tx[sfDomain.jsonName] = strHex(std::string(kMaxDomainLength, 'd'));
        for (auto i = 0uz; i < kTxCount; ++i)
            env(tx, MemoData{std::string(kMemoBytes, 'x')});
        env.close();

        auto const peer = makeCapturePeer<GetLedgerPeer>(env);
        auto const ask = [&](std::size_t numNodeIds) {
            auto const request = createRequest(numNodeIds);
            request->clear_ledgerhash();
            request->set_itype(protocol::liTX_NODE);
            request->set_ltype(protocol::ltCLOSED);
            request->set_querydepth(tuning::kMaxQueryDepth);
            return replyTo(*peer, request, std::vector<SHAMapNodeID>(numNodeIds));
        };

        auto const one = ask(1);
        if (!one)
        {
            fail("The peer sent no reply");
            return;
        }
        auto const perWalk = nodeCount(*one);
        BEAST_EXPECT(perWalk > kTxCount);

        // The walks repeat the nodes of the first, so the node that reaches the byte cap follows
        // from the node sizes of one walk.
        auto expected = 0uz;
        for (auto spent = 0uz; spent < tuning::kSoftMaxReplyBytes; ++expected)
            spent += one->nodes(static_cast<int>(expected % perWalk)).nodedata().size();
        BEAST_EXPECT(expected > perWalk);
        BEAST_EXPECT(expected < kSoft);
        BEAST_EXPECT((expected % perWalk) != 0);

        auto const reply = ask(kSoft);
        if (!reply)
        {
            fail("The peer sent no reply");
            return;
        }
        BEAST_EXPECT(nodeCount(*reply) == expected);
    }

    /**
     * @brief Check that the nodes before a missing node stay in the reply.
     *
     * The transaction set is loaded from a node store that lacks one inner
     * node of the walk, so the walk throws when it reads that node. The reply
     * holds the nodes that the walk of the complete map visits before it.
     */
    void
    testNodesBeforeMissingNodeStayInReply()
    {
        testcase("Nodes Before Missing Node Stay In Reply");

        static constexpr auto kItemCount = 300uz;
        static constexpr auto kDepth = 2u;

        Env env{*this};
        auto& family = env.app().getNodeFamily();

        // The complete map is unbacked, so the node store holds only what the test writes.
        SHAMap source{SHAMapType::TRANSACTION, family};
        source.setUnbacked();
        for (auto i = 0uz; i < kItemCount; ++i)
        {
            // A leaf holds at least 12 bytes.
            Serializer s;
            s.add64(static_cast<std::uint64_t>(i));
            s.add64(static_cast<std::uint64_t>(i));
            BEAST_EXPECT(source.addItem(
                SHAMapNodeType::TnTransactionNm,
                makeShamapitem(sha512Half(HashPrefix::TransactionId, s.slice()), s.slice())));
        }
        auto const setHash = source.getHash();

        // A transaction set reply holds no leaves below the node asked for.
        std::vector<Blob> whole;
        BEAST_EXPECT(source.getNodeFat(
            SHAMapNodeID{}, false, kDepth, [&](SHAMapNodeID const&, bool, Slice wire) {
                whole.emplace_back(wire.begin(), wire.end());
                return true;
            }));
        auto const missing = whole.size() / 2;
        if (!BEAST_EXPECT(missing > 1))
            return;
        auto const missingNode = SHAMapTreeNode::makeFromWire(makeSlice(whole[missing]));
        if (!BEAST_EXPECT(missingNode))
            return;

        BEAST_EXPECT(tests::storeNodesExcept(source, family.db(), missingNode->getHash()) > 0);
        auto const txSet =
            std::make_shared<SHAMap>(SHAMapType::TRANSACTION, setHash.asUInt256(), family);
        BEAST_EXPECT(txSet->fetchRoot(setHash, nullptr));
        env.app().getInboundTransactions().giveSet(setHash.asUInt256(), txSet, false);

        auto const peer = makeCapturePeer<GetLedgerPeer>(env);
        auto const request = std::make_shared<protocol::TMGetLedger>();
        request->set_itype(protocol::liTS_CANDIDATE);
        request->set_ledgerhash(setHash.asUInt256().data(), setHash.asUInt256().size());
        request->set_querydepth(kDepth);

        auto const reply = replyTo(*peer, request, std::vector<SHAMapNodeID>(1));
        if (!reply)
        {
            fail("The peer sent no reply");
            return;
        }
        if (!BEAST_EXPECT(nodeCount(*reply) == missing))
            return;
        for (auto i = 0uz; i < missing; ++i)
            BEAST_EXPECT(reply->nodes(static_cast<int>(i)).nodedata() == strOf(whole[i]));
    }

    void
    run() override
    {
        auto const limit = static_cast<std::size_t>(tuning::kHardMaxReplyNodes);
        testNodeIdCountAccepted(limit + 1, true);
        testNodeIdCountAccepted(limit, false);
        testNodeIdCountAccepted(limit - 1, false);
        testProcessLedgerRequestNodeCount(limit + 1);
        testProcessLedgerRequestNodeCount(limit);
        testProcessLedgerRequestNodeCount(limit - 1);
        testSoftNodeCapBetweenRequestedNodes();
        testOneByteBudgetForAllRequestedNodes();
        testNodesBeforeMissingNodeStayInReply();
    }
};

BEAST_DEFINE_TESTSUITE(TMGetLedger, overlay, xrpl);

}  // namespace xrpl::test
