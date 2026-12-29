#pragma once

#include <xrpl/basics/Log.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/tagged_integer.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/WrappedSink.h>
#include <xrpl/consensus/Consensus.h>
#include <xrpl/consensus/ConsensusCheckThrottle.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/consensus/ConsensusTypes.h>
#include <xrpl/consensus/Validations.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/json_writer.h>

#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>

#include <csf/BasicNetwork.h>
#include <csf/CollectorRef.h>
#include <csf/Proposal.h>
#include <csf/Scheduler.h>
#include <csf/SimTime.h>
#include <csf/TrustGraph.h>
#include <csf/Tx.h>
#include <csf/Validation.h>
#include <csf/events.h>
#include <csf/ledgers.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test::csf {

namespace bc = boost::container;

/**
 * A single peer in the simulation.
 *
 * This is the main work-horse of the consensus simulation framework and is
 * where many other components are integrated. The peer
 *
 *  - Implements the Callbacks required by Consensus
 *  - Manages trust & network connections with other peers
 *  - Issues events back to the simulation based on its actions for analysis
 *    by Collectors
 *  - Exposes most internal state for forcibly simulating arbitrary scenarios
 */
struct Peer
{
    /**
     * Basic wrapper of a proposed position taken by a peer.
     *
     * For real consensus, this would add additional data for serialization
     * and signing. For simulation, nothing extra is needed.
     */
    class Position
    {
    public:
        Position(Proposal const& p) : proposal_(p)
        {
        }

        Proposal const&
        proposal() const
        {
            return proposal_;
        }

        json::Value
        getJson() const
        {
            return proposal_.getJson();
        }

        static std::string
        render()
        {
            return "";
        }

    private:
        Proposal proposal_;
    };

    /**
     * Simulated delays in internal peer processing.
     */
    struct ProcessingDelays
    {
        /**
         * Delay in consensus calling doAccept to accepting and issuing
         * validation
         * TODO: This should be a function of the number of transactions
         */
        std::chrono::milliseconds ledgerAccept{0};

        /**
         * Delay in processing validations from remote peers
         */
        std::chrono::milliseconds recvValidation{0};

        // Return the receive delay for message type M, default is no delay
        // Received delay is the time from receiving the message to actually
        // handling it.
        template <class M>
        [[nodiscard]] SimDuration
        onReceive(M const&) const
        {
            return SimDuration{};
        }

        [[nodiscard]] SimDuration
        onReceive(Validation const&) const
        {
            return recvValidation;
        }
    };

    class TestConsensusLogger
    {
    };

    /**
     * Generic Validations adaptor that simply ignores recently stale
     * validations
     */
    class ValAdaptor
    {
        Peer& p_;

    public:
        struct Mutex
        {
            void
            lock()
            {
            }

            void
            unlock()
            {
            }
        };

        using Validation = csf::Validation;
        using Ledger = csf::Ledger;

        ValAdaptor(Peer& p) : p_{p}
        {
        }

        [[nodiscard]] NetClock::time_point
        now() const
        {
            return p_.now();
        }

        std::optional<Ledger>
        acquire(Ledger::ID const& lId)
        {
            if (Ledger const* ledger = p_.acquireLedger(lId))
                return *ledger;
            return std::nullopt;
        }
    };

    /**
     * Type definitions for generic consensus
     */
    using LedgerT = Ledger;
    using NodeIDT = PeerID;
    using NodeKeyT = PeerKey;
    using TxSetT = TxSet;
    using PeerPositionT = Position;
    using Result = ConsensusResult<Peer>;
    using NodeKey = Validation::NodeKey;

    /**
     * Logging support that prefixes messages with the peer ID
     */
    beast::WrappedSink sink;
    beast::Journal j;

    /**
     * Generic consensus
     */
    Consensus<Peer> consensus;

    /**
     * Our unique ID
     */
    PeerID id;

    /**
     * Current signing key
     */
    PeerKey key;

    /**
     * The oracle that manages unique ledgers
     */
    LedgerOracle& oracle;

    /**
     * Scheduler of events
     */
    Scheduler& scheduler;

    /**
     * Handle to network for sending messages
     */
    BasicNetwork<Peer*>& net;

    /**
     * Handle to Trust graph of network
     */
    TrustGraph<Peer*>& trustGraph;

    /**
     * openTxs that haven't been closed in a ledger yet
     */
    TxSetType openTxs;

    /**
     * The last ledger closed by this node
     */
    Ledger lastClosedLedger;

    /**
     * Ledgers this node has closed or loaded from the network
     */
    HashMap<Ledger::ID, Ledger> ledgers;

    /**
     * Validations from trusted nodes
     */
    Validations<ValAdaptor> validations;

    /**
     * The most recent ledger that has been fully validated by the network from
     * the perspective of this Peer
     */
    Ledger fullyValidatedLedger;

    //-------------------------------------------------------------------------
    // Store most network messages; these could be purged if memory use ever
    // becomes problematic

    /**
     * Map from Ledger::ID to vector of Positions with that ledger
     * as the prior ledger
     */
    bc::flat_map<Ledger::ID, std::vector<Proposal>> peerPositions;
    /**
     * TxSet associated with a TxSet::ID
     */
    bc::flat_map<TxSet::ID, TxSet> txSets;

    // Ledgers/TxSets we are acquiring and when that request times out
    bc::flat_map<Ledger::ID, SimTime> acquiringLedgers;
    bc::flat_map<TxSet::ID, SimTime> acquiringTxSets;

    /**
     * The number of ledgers this peer has completed
     */
    int completedLedgers = 0;

    /**
     * The number of ledgers this peer should complete before stopping to run
     */
    int targetLedgers = std::numeric_limits<int>::max();

    /**
     * Skew of time relative to the common scheduler clock
     */
    std::chrono::seconds clockSkew{0};

    /**
     * Simulated delays to use for internal processing
     */
    ProcessingDelays delays;

    /**
     * Whether to simulate running as validator or a tracking node
     */
    bool runAsValidator = true;

    // TODO: Consider removing these two, they are only a convenience for tests
    // Number of proposers in the prior round
    std::size_t prevProposers = 0;
    // Duration of prior round
    std::chrono::milliseconds prevRoundTime{};

    // Quorum of validations needed for a ledger to be fully validated
    // TODO: Use the logic in ValidatorList to set this dynamically
    std::size_t quorum = 0;

    HashSet<NodeKeyT> trustedKeys;

    // Simulation parameters
    ConsensusParms consensusParms;

    // Coalesces the checks that peer proposals and transaction sets trigger
    ConsensusCheckThrottle checkThrottle{consensusParms.eventCheckInterval};

    // The Perf consensus line of each round this peer accepted
    std::vector<std::string> consensusLines;

    // Trusted validations this peer's Validations judged stale
    std::size_t staleValidations = 0;

    // Offset of this peer's heartbeat from the start of the run
    SimDuration timerPhase{0};

    // Each relayed transaction is handled after a delay drawn uniformly from [0, txRelayJitter]
    SimDuration txRelayJitter{0};

    // Draws the transaction relay delays
    std::mt19937_64 txRelayRng{static_cast<std::uint64_t>(static_cast<std::uint32_t>(id))};

    // An open transaction joins the initial position only if the network
    // first saw it at least this long before close
    SimDuration txMinAge{consensusParms.txMinAgeAtClose};

    // When the network first saw each of this peer's open transactions, from
    // the time relayed with the transaction and bounded by when it arrived
    HashMap<Tx::ID, SimTime> txSeen;

    // Transaction batches: this peer seals the transactions submitted to it every batchInterval
    // and sends the batch to its linked peers, which hold it and acknowledge it to theirs; a batch
    // acknowledged by batchCertifyAcks peers (its author included) is certified, and a position
    // takes only certified batches sealed before the closing ledger opened.
    bool batchMode = false;
    SimDuration batchInterval{std::chrono::milliseconds{50}};
    std::size_t batchCertifyAcks = 2;
    // A certified batch this peer lacks is asked for again after this long
    SimDuration batchFetchRetry{std::chrono::milliseconds{250}};
    // Chance that each batch, acknowledgement, request or reply message is lost
    double batchLoss = 0;
    // Extra delay before this peer's batch and acknowledgement messages leave it
    SimDuration batchSendDelay{0};
    // Time from a batch's arrival to this peer holding it, as the check job waits under load
    SimDuration batchCheckDelay{0};
    // The lowest ledger a batch sealed now names: the one after the next once a ledger reached
    // consensus, as TxBatches::consensusReached
    Ledger::Seq sealFloor{0};

    // A sealed batch: author and sequence identify it
    struct TxBatchMsg
    {
        PeerID author;
        std::uint32_t seq = 0;
        // The ledger the author had open when it sealed the batch, or the one after the ledger it
        // was building
        Ledger::Seq sealedIn{0};
        TxSetType txs;
    };

    struct TxBatchState
    {
        std::optional<TxBatchMsg> batch;
        // A copy arrived and waits batchCheckDelay to be held
        bool checking = false;
        // The sealing ledger named by the first acknowledgement or copy
        std::optional<Ledger::Seq> sealedIn;
        std::set<PeerID> acks;
        std::vector<PeerID> sources;
        std::optional<SimTime> asked;
        std::size_t askCount = 0;
    };

    // Batches held or acknowledged, by (author, sequence)
    std::map<std::pair<PeerID, std::uint32_t>, TxBatchState> txBatches;
    std::vector<Tx> batchQueue;
    std::uint32_t nextBatchSeq = 0;
    std::mt19937_64 batchRng{static_cast<std::uint64_t>(static_cast<std::uint32_t>(id)) + 1};
    // Batch-layer messages lost and batches fetched after a loss
    std::size_t batchMessagesLost = 0;
    std::size_t batchesFetched = 0;

    /**
     * The collectors to report events to
     */
    CollectorRefs& collectors;

    /**
     * Constructor
     *
     * @param i Unique PeerID
     * @param s Simulation Scheduler
     * @param o Simulation Oracle
     * @param n Simulation network
     * @param tg Simulation trust graph
     * @param c Simulation collectors
     * @param jIn Simulation journal
     */
    Peer(
        PeerID i,
        Scheduler& s,
        LedgerOracle& o,
        BasicNetwork<Peer*>& n,
        TrustGraph<Peer*>& tg,
        CollectorRefs& c,
        beast::Journal jIn)
        : sink(jIn, "Peer " + to_string(i) + ": ")
        , j(sink)
        , consensus(s.clock(), *this, j)
        , id{i}
        , key{id, 0}
        , oracle{o}
        , scheduler{s}
        , net{n}
        , trustGraph(tg)
        , lastClosedLedger{Ledger::MakeGenesis{}}
        , validations{ValidationParms{}, s.clock(), *this}
        , fullyValidatedLedger{Ledger::MakeGenesis{}}
        , collectors{c}
    {
        // All peers start from the default constructed genesis ledger
        ledgers[lastClosedLedger.id()] = lastClosedLedger;

        // nodes always trust themselves . . SHOULD THEY?
        trustGraph.trust(this, this);
    }

    /**
     * Schedule the provided callback in `when` duration, but if
     * `when` is 0, call immediately
     */
    template <class T>
    void
    schedule(std::chrono::nanoseconds when, T&& what)
    {
        using namespace std::chrono_literals;

        if (when == 0ns)
        {
            what();
        }
        else
        {
            scheduler.in(when, std::forward<T>(what));
        }
    }

    // Issue a new event to the collectors
    template <class E>
    void
    issue(E const& event)
    {
        // Use the scheduler time and not the peer's (skewed) local time
        collectors.on(id, scheduler.now(), event);
    }

    //--------------------------------------------------------------------------
    // Trust and Network members
    // Methods for modifying and querying the network and trust graphs from
    // the perspective of this Peer

    //< Extend trust to a peer
    void
    trust(Peer& o)
    {
        trustGraph.trust(this, &o);
    }

    //< Revoke trust from a peer
    void
    untrust(Peer& o)
    {
        trustGraph.untrust(this, &o);
    }

    //< Check whether we trust a peer
    bool
    trusts(Peer& o)
    {
        return trustGraph.trusts(this, &o);
    }

    //< Check whether we trust a peer based on its ID
    bool
    trusts(PeerID const& oId)
    {
        return std::ranges::any_of(
            trustGraph.trustedPeers(this), [&oId](auto const p) { return p->id == oId; });
    }

    /**
     * Create network connection
     *
     * Creates a new outbound connection to another Peer if none exists
     *
     * @param o The peer with the inbound connection
     * @param dur The fixed delay for messages between the two Peers
     * @return Whether the connection was created.
     */

    bool
    connect(Peer& o, SimDuration dur)
    {
        return net.connect(this, &o, dur);
    }

    /**
     * Remove a network connection
     *
     * Removes a connection between peers if one exists
     *
     * @param o The peer we disconnect from
     * @return Whether the connection was removed
     */
    bool
    disconnect(Peer& o)
    {
        return net.disconnect(this, &o);
    }

    //--------------------------------------------------------------------------
    // Generic Consensus members

    // Attempt to acquire the Ledger associated with the given ID
    Ledger const*
    acquireLedger(Ledger::ID const& ledgerID)
    {
        if (auto const it = ledgers.find(ledgerID); it != ledgers.end())
        {
            return &it->second;
        }

        // No peers
        if (net.links(this).empty())
            return nullptr;

        // Don't retry if we already are acquiring it and haven't timed out
        auto const aIt = acquiringLedgers.find(ledgerID);
        if (aIt != acquiringLedgers.end())
        {
            if (scheduler.now() < aIt->second)
                return nullptr;
        }

        using namespace std::chrono_literals;
        SimDuration minDuration{10s};
        for (auto const link : net.links(this))
        {
            minDuration = std::min(minDuration, link.data.delay);

            // Send a message to neighbors to find the ledger
            net.send(this, link.target, [to = link.target, from = this, ledgerID] {
                if (auto const it = to->ledgers.find(ledgerID); it != to->ledgers.end())
                {
                    // if the ledger is found, send it back to the original
                    // requesting peer where it is added to the available
                    // ledgers
                    to->net.send(to, from, [from, ledger = it->second] {
                        from->acquiringLedgers.erase(ledger.id());
                        from->ledgers.emplace(ledger.id(), ledger);
                    });
                }
            });
        }
        acquiringLedgers[ledgerID] = scheduler.now() + 2 * minDuration;
        return nullptr;
    }

    // Attempt to acquire the TxSet associated with the given ID
    TxSet const*
    acquireTxSet(TxSet::ID const& setId)
    {
        if (auto const it = txSets.find(setId); it != txSets.end())
        {
            return &it->second;
        }

        // No peers
        if (net.links(this).empty())
            return nullptr;

        // Don't retry if we already are acquiring it and haven't timed out
        auto const aIt = acquiringTxSets.find(setId);
        if (aIt != acquiringTxSets.end())
        {
            if (scheduler.now() < aIt->second)
                return nullptr;
        }

        using namespace std::chrono_literals;
        SimDuration minDuration{10s};
        for (auto const link : net.links(this))
        {
            minDuration = std::min(minDuration, link.data.delay);
            // Send a message to neighbors to find the tx set
            net.send(this, link.target, [to = link.target, from = this, setId] {
                if (auto const it = to->txSets.find(setId); it != to->txSets.end())
                {
                    // If the txSet is found, send it back to the original
                    // requesting peer, where it is handled like a TxSet
                    // that was broadcast over the network
                    to->net.send(to, from, [from, txSet = it->second] {
                        from->acquiringTxSets.erase(txSet.id());
                        from->handle(txSet);
                    });
                }
            });
        }
        acquiringTxSets[setId] = scheduler.now() + 2 * minDuration;
        return nullptr;
    }

    bool
    hasOpenTransactions() const
    {
        return !openTxs.empty();
    }

    std::size_t
    proposersValidated(Ledger::ID const& prevLedger)
    {
        return validations.numTrustedForLedger(prevLedger);
    }

    std::size_t
    proposersFinished(Ledger const& prevLedger, Ledger::ID const& prevLedgerID)
    {
        return validations.getNodesAfter(prevLedger, prevLedgerID);
    }

    Result
    onClose(Ledger const& prevLedger, NetClock::time_point closeTime, ConsensusMode mode)
    {
        // With fastRounds a transaction joins the position once first seen txMinAge before close;
        // one placed in openTxs directly has no first-seen time and joins at once.
        TxSetType position;
        TxSetType young;
        auto const batched =
            batchMode ? positionTxs(prevLedger.seq() + Ledger::Seq{1}) : TxSetType{};
        for (Tx const& tx : openTxs)
        {
            auto const seen = txSeen.find(tx.id());
            if (batchMode ? !batched.contains(tx)
                          : (consensusParms.fastRounds && seen != txSeen.end() &&
                             scheduler.now() - seen->second < txMinAge))
            {
                young.insert(young.end(), tx);
            }
            else
            {
                position.insert(position.end(), tx);
            }
        }
        issue(CloseLedger{.prevLedger = prevLedger, .txs = position, .young = young});

        auto const positionId = TxSet::calcID(position);
        return Result(
            TxSet{std::move(position)},
            Proposal(prevLedger.id(), Proposal::kSeqJoin, positionId, closeTime, now(), id));
    }

    void
    onForceAccept(
        Result const& result,
        Ledger const& prevLedger,
        NetClock::duration const& closeResolution,
        ConsensusCloseTimes const& rawCloseTimes,
        ConsensusMode const& mode,
        json::Value const& consensusJson)
    {
        onAccept(
            result, prevLedger, closeResolution, rawCloseTimes, mode, consensusJson, validating());
    }

    void
    onAccept(
        Result const& result,
        Ledger const& prevLedger,
        NetClock::duration const& closeResolution,
        ConsensusCloseTimes const& rawCloseTimes,
        ConsensusMode const& mode,
        json::Value const& consensusJson,
        bool const validating)
    {
        consensusLines.push_back(
            consensusPerfLine(static_cast<std::uint32_t>(prevLedger.seq()) + 1, result.stats));
        sealFloor = prevLedger.seq() + Ledger::Seq{2};
        schedule(delays.ledgerAccept, [mode, result, prevLedger, closeResolution, this] {
            bool const proposing = mode == ConsensusMode::Proposing;
            bool const consensusFail = result.state == ConsensusState::MovedOn;

            TxSet const acceptedTxs = injectTxs(prevLedger, result.txns);
            Ledger const newLedger = oracle.accept(
                prevLedger, acceptedTxs.txs(), closeResolution, result.position.closeTime());
            ledgers[newLedger.id()] = newLedger;

            issue(AcceptLedger{.ledger = newLedger, .prior = lastClosedLedger});
            prevProposers = result.proposers;
            prevRoundTime = result.roundTime.read();
            lastClosedLedger = newLedger;

            for (Tx const& tx : openTxs)
            {
                if (acceptedTxs.exists(tx.id()))
                    txSeen.erase(tx.id());
            }
            auto const removed = std::ranges::remove_if(
                openTxs, [&](Tx const& tx) { return acceptedTxs.exists(tx.id()); });
            openTxs.erase(removed.begin(), removed.end());
            std::erase_if(txBatches, [&newLedger](auto const& b) {
                return b.second.batch &&
                    b.second.batch->sealedIn + Ledger::Seq{5} < newLedger.seq();
            });

            // Only send validation if the new ledger is compatible with our
            // fully validated ledger
            bool const isCompatible = newLedger.isAncestor(fullyValidatedLedger);

            // Can only send one validated ledger per seq
            if (runAsValidator && isCompatible && !consensusFail &&
                validations.canValidateSeq(newLedger.seq()))
            {
                bool const isFull = proposing;

                Validation const v{newLedger.id(), newLedger.seq(), now(), now(), key, id, isFull};
                // share the new validation; it is trusted by the receiver
                share(v);
                // we trust ourselves
                addTrustedValidation(v);
            }

            checkFullyValidated(newLedger);

            // kick off the next round...
            // in the actual implementation, this passes back through
            // network ops
            ++completedLedgers;
            // startRound sets the LCL state, so we need to call it once after
            // the last requested round completes
            if (completedLedgers <= targetLedgers)
            {
                startRound();
            }
        });
    }

    // Earliest allowed sequence number when checking for ledgers with more
    // validations than our current ledger
    Ledger::Seq
    earliestAllowedSeq() const
    {
        return fullyValidatedLedger.seq();
    }

    Ledger::ID
    getPrevLedger(Ledger::ID const& ledgerID, Ledger const& ledger, ConsensusMode mode)
    {
        // only do if we are past the genesis ledger
        if (ledger.seq() == Ledger::Seq{0})
            return ledgerID;

        Ledger::ID const netLgr = validations.getPreferred(ledger, earliestAllowedSeq());

        if (netLgr != ledgerID)
        {
            JLOG(j.trace()) << json::Compact(validations.getJsonTrie());
            issue(WrongPrevLedger{.wrong = ledgerID, .right = netLgr});
        }

        return netLgr;
    }

    void
    propose(Proposal const& pos)
    {
        share(pos);
    }

    ConsensusParms const&
    parms() const
    {
        return consensusParms;
    }

    // Not interested in tracking consensus mode changes for now
    void
    onModeChange(ConsensusMode, ConsensusMode)
    {
    }

    // Share a message by broadcasting to all connected peers
    template <class M>
    void
    share(M const& m)
    {
        issue(Share<M>{m});
        send(BroadcastMesg<M>{m, router.nextSeq++, this->id}, this->id);
    }

    // Unwrap the Position and share the raw proposal
    void
    share(Position const& p)
    {
        share(p.proposal());
    }

    //--------------------------------------------------------------------------
    // Validation members

    /**
     * Add a trusted validation and return true if it is worth forwarding
     */
    bool
    addTrustedValidation(Validation v)
    {
        v.setTrusted();
        v.setSeen(now());
        ValStatus const res = validations.add(v.nodeID(), v);

        if (res == ValStatus::Stale)
        {
            ++staleValidations;
            return false;
        }

        // Acquire will try to get from network if not already local
        if (Ledger const* lgr = acquireLedger(v.ledgerID()))
            checkFullyValidated(*lgr);
        return true;
    }

    /**
     * Check if a new ledger can be deemed fully validated
     */
    void
    checkFullyValidated(Ledger const& ledger)
    {
        // Only consider ledgers newer than our last fully validated ledger
        if (ledger.seq() <= fullyValidatedLedger.seq())
            return;

        std::size_t const count = validations.numTrustedForLedger(ledger.id());
        std::size_t const numTrustedPeers = trustGraph.graph().outDegree(this);
        quorum = static_cast<std::size_t>(std::ceil(numTrustedPeers * 0.8));
        if (count >= quorum && ledger.isAncestor(fullyValidatedLedger))
        {
            issue(FullyValidateLedger{.ledger = ledger, .prior = fullyValidatedLedger});
            fullyValidatedLedger = ledger;
        }
    }

    //-------------------------------------------------------------------------
    // Peer messaging members

    // Basic Sequence number router
    //   A message that will be flooded across the network is tagged with a
    //   sequence number by the origin node in a BroadcastMesg. Receivers will
    //   ignore a message as stale if they've already processed a newer sequence
    //   number, or will process and potentially relay the message along.
    //
    //  The various bool handle(MessageType) members do the actual processing
    //  and should return true if the message should continue to be sent to
    //  peers.
    //
    //  WARN: This assumes messages are received and processed in the order they
    //        are sent, so that a peer receives a message with seq 1 from node 0
    //        before seq 2 from node 0, etc.
    //  TODO: Break this out into a class and identify type interface to allow
    //        alternate routing strategies
    template <class M>
    struct BroadcastMesg
    {
        M msg;
        std::size_t seq;
        PeerID origin;
    };

    struct Router
    {
        std::size_t nextSeq = 1;
        bc::flat_map<PeerID, std::size_t> lastObservedSeq;
    };

    Router router;

    // Send a broadcast message to all peers
    template <class M>
    void
    send(BroadcastMesg<M> const& bm, PeerID from)
    {
        for (auto const link : net.links(this))
        {
            if (link.target->id != from && link.target->id != bm.origin)
            {
                // cheat and don't bother sending if we know it has already been
                // used on the other end
                if (link.target->router.lastObservedSeq[bm.origin] < bm.seq)
                {
                    issue(Relay<M>{link.target->id, bm.msg});
                    net.send(this, link.target, [to = link.target, bm, id = this->id] {
                        to->receive(bm, id);
                    });
                }
            }
        }
    }

    // Receive a shared message, process it and consider continuing to relay it
    template <class M>
    void
    receive(BroadcastMesg<M> const& bm, PeerID from)
    {
        issue(Receive<M>{from, bm.msg});
        if (router.lastObservedSeq[bm.origin] < bm.seq)
        {
            router.lastObservedSeq[bm.origin] = bm.seq;
            schedule(delays.onReceive(bm.msg) + relayJitter(bm.msg), [this, bm, from] {
                if (handle(bm.msg))
                    send(bm, from);
            });
        }
    }

    // Extra delay before handling a relayed message; only transactions get one
    template <class M>
    SimDuration
    relayJitter(M const&)
    {
        return SimDuration{};
    }

    SimDuration
    relayJitter(Tx const&)
    {
        if (txRelayJitter == SimDuration{})
            return SimDuration{};
        std::uniform_int_distribution<SimDuration::rep> dist(0, txRelayJitter.count());
        return SimDuration{dist(txRelayRng)};
    }

    // Type specific receive handlers, return true if the message should
    // continue to be broadcast to peers
    bool
    handle(Proposal const& p)
    {
        // Only relay untrusted proposals on the same ledger
        if (!trusts(p.nodeID()))
            return p.prevLedger() == lastClosedLedger.id();

        // Our own proposal relayed back is dropped, as NetworkOPs does
        if (p.nodeID() == id)
            return false;

        // TODO: This always suppresses relay of peer positions already seen
        // Should it allow forwarding if for a recent ledger ?
        auto& dest = peerPositions[p.prevLedger()];
        if (std::ranges::find(dest, p) != dest.end())
            return false;

        dest.push_back(p);

        // Rely on consensus to decide whether to relay
        bool const relay = consensus.peerProposal(now(), Position{p});
        if (relay)
            scheduleCheck();
        return relay;
    }

    bool
    handle(TxSet const& txs)
    {
        bool const inserted = txSets.insert(std::make_pair(txs.id(), txs)).second;
        if (inserted)
        {
            consensus.gotTxSet(now(), txs);
            scheduleCheck();
        }
        // relay only if new
        return inserted;
    }

    // Arm a consensus check, as NetworkOPs does for a proposal or transaction set
    void
    scheduleCheck()
    {
        if (auto const delay = checkThrottle.request(scheduler.now()))
        {
            scheduler.in(*delay, [this] {
                checkThrottle.started(scheduler.now());
                if (completedLedgers < targetLedgers)
                    consensus.timerEntry(now());
            });
        }
    }

    bool
    handle(Tx const& tx)
    {
        // Ignore and suppress relay of transactions already in last ledger
        TxSetType const& lastClosedTxs = lastClosedLedger.txs();
        if (lastClosedTxs.contains(tx))
            return false;

        // only relay if it was new to our open ledger
        if (!openTxs.insert(tx).second)
            return false;
        // With fastRounds a relayed first-seen time counts, at most txMinAge before arrival
        auto const arrived = scheduler.now();
        auto const seen = consensusParms.fastRounds && tx.firstSeen()
            ? std::clamp(*tx.firstSeen(), arrived - txMinAge, arrived)
            : arrived;
        txSeen.emplace(tx.id(), seen);
        return true;
    }

    bool
    handle(Validation const& v)
    {
        // TODO: This is not relaying untrusted validations
        if (!trusts(v.nodeID()))
            return false;

        // Will only relay if current
        bool const relay = addTrustedValidation(v);
        // With fastRounds a close may wait for the previous ledger's builds
        if (consensusParms.fastRounds && consensus.phase() == ConsensusPhase::Open)
            scheduleCheck();
        return relay;
    }

    bool
    haveValidated() const
    {
        return fullyValidatedLedger.seq() > Ledger::Seq{0};
    }

    Ledger::Seq
    getValidLedgerIndex() const
    {
        return earliestAllowedSeq();
    }

    std::pair<std::size_t, HashSet<NodeIDT>>
    getQuorumKeys()
    {
        HashSet<NodeIDT> nodes;
        for (auto const p : trustGraph.trustedPeers(this))
            nodes.insert(p->id);
        return {quorum, nodes};
    }

    std::size_t
    getLaggards(Ledger::Seq const seq, HashSet<NodeIDT>& trusted)
    {
        return validations.laggards(seq, trusted);
    }

    bool
    validator() const
    {
        return runAsValidator;
    }

    void
    updateOperatingMode(std::size_t const positions) const
    {
    }

    static bool
    validating()
    {
        // does not matter
        return false;
    }

    //--------------------------------------------------------------------------
    //  A locally submitted transaction
    void
    submit(Tx const& tx)
    {
        issue(SubmitTx{tx});
        if (batchMode)
        {
            if (!lastClosedLedger.txs().contains(tx) && openTxs.insert(tx).second)
                batchQueue.push_back(tx);
            return;
        }
        Tx stamped{tx};
        if (!stamped.firstSeen())
            stamped.setFirstSeen(scheduler.now());
        if (handle(stamped))
            share(stamped);
    }

    //--------------------------------------------------------------------------
    // Transaction batch members

    // Sends `f` to `to` over the link after batchSendDelay, unless the message is lost
    template <class F>
    void
    sendBatchMessage(Peer* to, F&& f)
    {
        if (batchLoss > 0 && std::bernoulli_distribution(batchLoss)(batchRng))
        {
            ++batchMessagesLost;
            return;
        }
        if (batchSendDelay == SimDuration{})
        {
            net.send(this, to, std::forward<F>(f));
            return;
        }
        scheduler.in(batchSendDelay, [this, to, f = std::forward<F>(f)] { net.send(this, to, f); });
    }

    [[nodiscard]] bool
    certified(TxBatchState const& b) const
    {
        return b.acks.size() >= batchCertifyAcks;
    }

    // Transactions of the certified batches held that were sealed before `closing` opened
    [[nodiscard]] TxSetType
    positionTxs(Ledger::Seq closing) const
    {
        TxSetType out;
        for (auto const& [_, b] : txBatches)
        {
            if (b.batch && b.batch->sealedIn < closing && certified(b))
                out.insert(b.batch->txs.begin(), b.batch->txs.end());
        }
        return out;
    }

    // A disputed transaction is adopted when a certified batch this peer holds, sealed before the
    // ledger after `prevLedger` opened, carries it and `prevLedger` does not
    [[nodiscard]] bool
    mustInclude(Ledger const& prevLedger, Tx const& tx) const
    {
        if (!batchMode || prevLedger.txs().contains(tx))
            return false;
        auto const closing = prevLedger.seq() + Ledger::Seq{1};
        return std::ranges::any_of(txBatches, [&](auto const& entry) {
            auto const& b = entry.second;
            return b.batch && b.batch->sealedIn < closing && certified(b) &&
                b.batch->txs.contains(tx);
        });
    }

    // Whether a certified batch sealed before the ledger after `prevLedger` opened, recent enough
    // to enter its position, is neither held nor stale here
    [[nodiscard]] bool
    positionPending(Ledger const& prevLedger) const
    {
        if (!batchMode)
            return false;
        auto const closing = prevLedger.seq() + Ledger::Seq{1};
        return std::ranges::any_of(txBatches, [&](auto const& entry) {
            auto const& b = entry.second;
            return !b.batch && b.sealedIn && *b.sealedIn < closing &&
                *b.sealedIn + Ledger::Seq{5} >= lastClosedLedger.seq() && certified(b);
        });
    }

    // Seals the queued transactions, then asks again for certified batches still missing
    void
    batchTick()
    {
        if (!batchQueue.empty())
        {
            TxBatchMsg const batch{
                .author = id,
                .seq = ++nextBatchSeq,
                .sealedIn = std::max(lastClosedLedger.seq() + Ledger::Seq{1}, sealFloor),
                .txs = TxSetType(batchQueue.begin(), batchQueue.end())};
            batchQueue.clear();
            auto& state = txBatches[{id, batch.seq}];
            state.batch = batch;
            state.acks.insert(id);
            for (auto const link : net.links(this))
            {
                sendBatchMessage(link.target, [to = link.target, batch, from = id] {
                    to->receiveBatch(batch, from);
                });
            }
        }
        auto const now = scheduler.now();
        for (auto& [key, b] : txBatches)
        {
            if (b.batch || b.checking || !certified(b) || b.sources.empty() ||
                (b.asked && now - *b.asked < batchFetchRetry))
                continue;
            askBatch(key, b, b.sources[b.askCount++ % b.sources.size()]);
        }
        if (completedLedgers < targetLedgers)
            scheduler.in(batchInterval, [this] { batchTick(); });
    }

    void
    askBatch(std::pair<PeerID, std::uint32_t> const& key, TxBatchState& b, PeerID source)
    {
        b.asked = scheduler.now();
        for (auto const link : net.links(this))
        {
            if (link.target->id != source)
                continue;
            sendBatchMessage(link.target, [to = link.target, from = this, key] {
                auto const it = to->txBatches.find(key);
                if (it == to->txBatches.end() || !it->second.batch)
                    return;
                to->sendBatchMessage(from, [from, batch = *it->second.batch, by = to->id] {
                    if (from->receiveBatch(batch, by))
                        ++from->batchesFetched;
                });
            });
        }
    }

    // Takes the first copy of a batch and holds it after batchCheckDelay; later copies are dropped
    bool
    receiveBatch(TxBatchMsg const& batch, PeerID from)
    {
        auto& b = txBatches[{batch.author, batch.seq}];
        if (b.batch || b.checking)
            return false;
        b.sealedIn = batch.sealedIn;
        if (batchCheckDelay == SimDuration{})
            return holdBatch(batch, from);
        b.checking = true;
        scheduler.in(batchCheckDelay, [this, batch, from] {
            txBatches[{batch.author, batch.seq}].checking = false;
            holdBatch(batch, from);
        });
        return true;
    }

    // Holds a batch, counts its author's acknowledgement and acknowledges it to its linked peers
    bool
    holdBatch(TxBatchMsg const& batch, PeerID from)
    {
        // A batch sealed too long before the last closed ledger is stale, as TxBatchStore::add
        if (batch.sealedIn + Ledger::Seq{5} < lastClosedLedger.seq())
            return false;
        auto& b = txBatches[{batch.author, batch.seq}];
        if (b.batch)
            return false;
        b.batch = batch;
        b.acks.insert(batch.author);
        b.acks.insert(id);
        if (std::ranges::find(b.sources, from) == b.sources.end())
            b.sources.push_back(from);
        for (Tx const& tx : batch.txs)
        {
            if (!lastClosedLedger.txs().contains(tx))
                openTxs.insert(tx);
        }
        for (auto const link : net.links(this))
        {
            sendBatchMessage(
                link.target,
                [to = link.target,
                 key = std::pair{batch.author, batch.seq},
                 by = id,
                 sealedIn = batch.sealedIn] { to->receiveAck(key, by, sealedIn); });
        }
        // A close may be waiting for this batch, as NetworkOPs::batchHeld
        if (consensus.phase() == ConsensusPhase::Open)
            scheduleCheck();
        return true;
    }

    // An acknowledgement names the batch's sealing ledger; a certified batch with no copy here is
    // asked for at once from the acknowledger
    void
    receiveAck(std::pair<PeerID, std::uint32_t> const& key, PeerID by, Ledger::Seq sealedIn)
    {
        auto& b = txBatches[key];
        b.acks.insert(by);
        if (!b.sealedIn)
            b.sealedIn = sealedIn;
        if (std::ranges::find(b.sources, by) == b.sources.end())
            b.sources.push_back(by);
        if (!b.batch && !b.checking && certified(b) && !b.asked)
            askBatch(key, b, by);
    }

    //--------------------------------------------------------------------------
    // Simulation "driver" members

    /**
     * Heartbeat timer call
     */
    void
    timerEntry()
    {
        consensus.timerEntry(now());
        // only reschedule if not completed
        if (completedLedgers < targetLedgers)
            scheduler.in(parms().ledgerGRANULARITY, [this] { timerEntry(); });
    }

    // Called to begin the next round
    void
    startRound()
    {
        // Between rounds, we take the majority ledger
        // In the future, consider taking peer dominant ledger if no validations
        // yet
        Ledger::ID bestLCL = validations.getPreferred(lastClosedLedger, earliestAllowedSeq());
        if (bestLCL == Ledger::ID{0})
            bestLCL = lastClosedLedger.id();

        issue(StartRound{.bestLedger = bestLCL, .prevLedger = lastClosedLedger});

        // Not yet modeling dynamic UNL.
        HashSet<PeerID> const nowUntrusted;
        consensus.startRound(now(), bestLCL, lastClosedLedger, nowUntrusted, runAsValidator, {});
    }

    // Start the consensus process assuming it is not yet running
    // This runs forever unless targetLedgers is specified
    void
    start()
    {
        // TODO: Expire validations less frequently?
        validations.expire(j);
        scheduler.in(parms().ledgerGRANULARITY + timerPhase, [&] { timerEntry(); });
        if (batchMode)
            scheduler.in(batchInterval, [this] { batchTick(); });
        startRound();
    }

    NetClock::time_point
    now() const
    {
        // We don't care about the actual epochs, but do want the
        // generated NetClock time to be well past its epoch to ensure
        // any subtractions of two NetClock::time_point in the consensus
        // code are positive. (e.g. proposeFRESHNESS)
        using namespace std::chrono;
        using namespace std::chrono_literals;
        return NetClock::time_point(
            duration_cast<NetClock::duration>(
                scheduler.now().time_since_epoch() + 86400s + clockSkew));
    }

    Ledger::ID
    prevLedgerID() const
    {
        return consensus.prevLedgerID();
    }

    //-------------------------------------------------------------------------
    // Injects a specific transaction when generating the ledger following
    // the provided sequence.  This allows simulating a byzantine failure in
    // which a node generates the wrong ledger, even when consensus worked
    // properly.
    // TODO: Make this more robust
    HashMap<Ledger::Seq, Tx> txInjections;

    /**
     * Inject non-consensus Tx
     *
     * Injects a transactionsinto the ledger following prevLedger's sequence
     * number.
     *
     * @param prevLedger The ledger we are building the new ledger on top of
     * @param src The Consensus TxSet
     * @return Consensus TxSet with inject transactions added if prevLedger.seq
     *         matches a previously registered Tx.
     */
    TxSet
    injectTxs(Ledger prevLedger, TxSet const& src)
    {
        auto const it = txInjections.find(prevLedger.seq());

        if (it == txInjections.end())
            return src;
        TxSetType res{src.txs()};
        res.insert(it->second);

        return TxSet{res};
    }
};

}  // namespace xrpl::test::csf
