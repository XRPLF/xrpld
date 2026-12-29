#pragma once

#include <xrpl/basics/Log.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/clock/abstract_clock.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/consensus/ConsensusProposal.h>
#include <xrpl/consensus/ConsensusTypes.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/json_writer.h>
#include <xrpl/ledger/LedgerTiming.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * Determines whether the current ledger should close at this time.
 *
 * This function should be called when a ledger is open and there is no close
 * in progress, or when a transaction is received and no close is in progress.
 *
 * @param anyTransactions indicates whether any transactions have been received
 * @param prevProposers proposers in the last closing
 * @param proposersClosed proposers who have currently closed this ledger
 * @param proposersValidated proposers who have validated the last closed
 *                           ledger
 * @param prevRoundTime time for the previous ledger to reach consensus
 * @param timeSincePrevClose  time since the previous ledger's (possibly
 * rounded) close time
 * @param openTime     duration this ledger has been open
 * @param idleInterval the network's desired idle interval
 * @param parms        Consensus constant parameters
 * @param j            journal for logging
 * @param clog         log object to which to append
 * @return The rule that closes the ledger now, or nothing to keep it open
 */
std::optional<ConsensusOpenEnd>
shouldCloseLedger(
    bool anyTransactions,
    std::size_t prevProposers,
    std::size_t proposersClosed,
    std::size_t proposersValidated,
    std::chrono::milliseconds prevRoundTime,
    std::chrono::milliseconds timeSincePrevClose,
    std::chrono::milliseconds openTime,
    std::chrono::milliseconds idleInterval,
    ConsensusParms const& parms,
    beast::Journal j,
    std::unique_ptr<std::stringstream> const& clog = {});

/**
 * Whether agreeing proposers reach the consensus percentage.
 *
 * @param agreeing   proposers who agree with us (not including us)
 * @param total      proposers (not including us)
 * @param countSelf  whether to count ourselves
 * @param minConsensusPct percentage needed
 * @param reachedMax whether ledgerMaxConsensus has passed, which alone allows
 *                   consensus with no proposers
 * @param stalled    whether every dispute stalled, which allows consensus
 * @param clog       log object to which to append
 */
bool
checkConsensusReached(
    std::size_t agreeing,
    std::size_t total,
    bool countSelf,
    std::size_t minConsensusPct,
    bool reachedMax,
    bool stalled,
    std::unique_ptr<std::stringstream> const& clog);

/**
 * The Perf journal line for an accepted round.
 *
 * @param seq   sequence of the accepted ledger
 * @param stats the round's timing and outcome
 * @return "consensus seq=... open_ms=... establish_ended_by=..."
 */
std::string
consensusPerfLine(std::uint32_t seq, ConsensusRoundStats const& stats);

/**
 * Determine whether the network reached consensus and whether we joined.
 *
 * @param prevProposers proposers in the last closing (not including us)
 * @param currentProposers proposers in this closing so far (not including us)
 * @param currentAgree proposers who agree with us
 * @param currentFinished proposers who have validated a ledger after this one
 * @param previousAgreeTime how long, in milliseconds, it took to agree on the
 *                          last ledger
 * @param currentAgreeTime how long, in milliseconds, we've been trying to
 *                         agree
 * @param stalled the network appears to be stalled, where
 *        neither we nor our peers have changed their vote on any disputes in a
 *        while. This is undesirable, and should be rare, and will cause us to
 *        end consensus without 80% agreement.
 * @param minConsensusWaived agreement need not wait for ledgerMinConsensus,
 *        because the positions it waits for are already in
 * @param parms            Consensus constant parameters
 * @param proposing        whether we should count ourselves
 * @param j                journal for logging
 * @param clog             log object to which to append
 */
ConsensusState
checkConsensus(
    std::size_t prevProposers,
    std::size_t currentProposers,
    std::size_t currentAgree,
    std::size_t currentFinished,
    std::chrono::milliseconds previousAgreeTime,
    std::chrono::milliseconds currentAgreeTime,
    bool stalled,
    bool minConsensusWaived,
    ConsensusParms const& parms,
    bool proposing,
    beast::Journal j,
    std::unique_ptr<std::stringstream> const& clog = {});

/**
 * Generic implementation of consensus algorithm.
 *
 * Achieves consensus on the next ledger.
 *
 * Two things need consensus:
 *
 *   1.  The set of transactions included in the ledger.
 *   2.  The close time for the ledger.
 *
 * The basic flow:
 *
 *   1. A call to `startRound` places the node in the `Open` phase.  In this
 *      phase, the node is waiting for transactions to include in its open
 *      ledger. With ConsensusParms::fastRounds, a round on the ledger this
 *      node just built counts as open from when the previous round reached
 *      consensus, so its open phase overlaps the build. Such a round closes
 *      only once more than half of the previous proposers have built the
 *      previous ledger (validated it, or closed the ledger after it), or once
 *      it has been open ledgerMaxConsensus, so a node that builds faster than
 *      the others does not close ahead of them.
 *   2. Successive calls to `timerEntry` check if the node can close the ledger.
 *      Once the node `Close`s the open ledger, it transitions to the
 *      `Establish` phase.  In this phase, the node shares/receives peer
 *      proposals on which transactions should be accepted in the closed ledger.
 *   3. During a subsequent call to `timerEntry`, the node determines it has
 *      reached consensus with its peers on which transactions to include. It
 *      transitions to the `Accept` phase. In this phase, the node works on
 *      applying the transactions to the prior ledger to generate a new closed
 *      ledger. Once the new ledger is completed, the node shares the validated
 *      ledger with the network, does some book-keeping, then makes a call to
 *      `startRound` to start the cycle again.
 *
 * This class uses a generic interface to allow adapting Consensus for specific
 * applications. The Adaptor template implements a set of helper functions that
 * plug the consensus algorithm into a specific application.  It also identifies
 * the types that play important roles in Consensus (transactions, ledgers, ...).
 * The code stubs below outline the interface and type requirements.  The traits
 * types must be copy constructible and assignable.
 *
 * @warning The generic implementation is not thread safe and the public methods
 * are not intended to be run concurrently.  When in a concurrent environment,
 * the application is responsible for ensuring thread-safety.  Simply locking
 * whenever touching the Consensus instance is one option.
 *
 * @code
 * // A single transaction
 * struct Tx
 * {
 *   // Unique identifier of transaction
 *   using ID = ...;
 *
 *   ID id() const;
 *
 * };
 *
 * // A set of transactions
 * struct TxSet
 * {
 *   // Unique ID of TxSet (not of Tx)
 *   using ID = ...;
 *   // Type of individual transaction comprising the TxSet
 *   using Tx = Tx;
 *
 *   bool exists(Tx::ID const &) const;
 *   // Return value should have semantics like Tx const *
 *   Tx const * find(Tx::ID const &) const ;
 *   ID const & id() const;
 *
 *   // Return set of transactions that are not common to this set or other
 *   // boolean indicates which set it was in
 *   std::map<Tx::ID, bool> compare(TxSet const & other) const;
 *
 *   // A mutable view of transactions
 *   struct MutableTxSet
 *   {
 *       MutableTxSet(TxSet const &);
 *       bool insert(Tx const &);
 *       bool erase(Tx::ID const &);
 *   };
 *
 *   // Construct from a mutable view.
 *   TxSet(MutableTxSet const &);
 *
 *   // Alternatively, if the TxSet is itself mutable
 *   // just alias MutableTxSet = TxSet
 *
 * };
 *
 * // Agreed upon state that consensus transactions will modify
 * struct Ledger
 * {
 *   using ID = ...;
 *   using Seq = ...;
 *
 *   // Unique identifier of ledger
 *   ID const id() const;
 *   Seq seq() const;
 *   auto closeTimeResolution() const;
 *   auto closeAgree() const;
 *   auto closeTime() const;
 *   auto parentCloseTime() const;
 *   json::Value getJson() const;
 * };
 *
 * // Wraps a peer's ConsensusProposal
 * struct PeerPosition
 * {
 *   ConsensusProposal<
 *       std::uint32_t, //NodeID,
 *       typename Ledger::ID,
 *       typename TxSet::ID> const &
 *   proposal() const;
 *
 * };
 *
 *
 * class Adaptor
 * {
 * public:
 *     //-----------------------------------------------------------------------
 *     // Define consensus types
 *     using Ledger_t = Ledger;
 *     using NodeID_t = std::uint32_t;
 *     using TxSet_t = TxSet;
 *     using PeerPosition_t = PeerPosition;
 *
 *     //-----------------------------------------------------------------------
 *     //
 *     // Attempt to acquire a specific ledger.
 *     std::optional<Ledger> acquireLedger(Ledger::ID const & ledgerID);
 *
 *     // Acquire the transaction set associated with a proposed position.
 *     std::optional<TxSet> acquireTxSet(TxSet::ID const & setID);
 *
 *     // Whether any transactions are in the open ledger
 *     bool hasOpenTransactions() const;
 *
 *     // Whether the ledger after prevLedger must carry the disputed tx; such
 *     // a tx is adopted, not voted on, once no consensus without it can form,
 *     // until the late avalanche state
 *     bool mustInclude(Ledger const & prevLedger, Tx const & tx) const;
 *
 *     // Whether the initial position for the ledger after prevLedger still
 *     // lacks input this node expects to hold shortly; the close waits for it
 *     // up to ledgerMaxCloseWait
 *     bool positionPending(Ledger const & prevLedger) const;
 *
 *     // Number of proposers that have validated the given ledger
 *     std::size_t proposersValidated(Ledger::ID const & prevLedger) const;
 *
 *     // Number of proposers that have validated a ledger descended from the
 *     // given ledger; if prevLedger.id() != prevLedgerID, use prevLedgerID
 *     // for the determination
 *     std::size_t proposersFinished(Ledger const & prevLedger,
 *                                   Ledger::ID const & prevLedger) const;
 *
 *     // Return the ID of the last closed (and validated) ledger that the
 *     // application thinks consensus should use as the prior ledger.
 *     Ledger::ID getPrevLedger(Ledger::ID const & prevLedgerID,
 *                     Ledger const & prevLedger,
 *                     Mode mode);
 *
 *     // Called whenever consensus operating mode changes
 *     void onModeChange(ConsensusMode before, ConsensusMode after);
 *
 *     // Called when ledger closes
 *     Result onClose(Ledger const &, Ledger const & prev, Mode mode);
 *
 *     // Called when ledger is accepted by consensus
 *     void onAccept(Result const & result,
 *       RCLCxLedger const & prevLedger,
 *       NetClock::duration closeResolution,
 *       CloseTimes const & rawCloseTimes,
 *       Mode const & mode);
 *
 *     // Called when ledger was forcibly accepted by consensus via the simulate
 *     // function.
 *     void onForceAccept(Result const & result,
 *       RCLCxLedger const & prevLedger,
 *       NetClock::duration closeResolution,
 *       CloseTimes const & rawCloseTimes,
 *       Mode const & mode);
 *
 *     // Propose the position to peers.
 *     void propose(ConsensusProposal<...> const & pos);
 *
 *     // Share a received peer proposal with other peer's.
 *     void share(PeerPosition_t const & prop);
 *
 *     // Share a disputed transaction with peers
 *     void share(Txn const & tx);
 *
 *     // Share given transaction set with peers
 *     void share(TxSet const &s);
 *
 *     // Consensus timing parameters and constants
 *     ConsensusParms const &
 *     parms() const;
 * };
 * @endcode
 *
 * @tparam Adaptor Defines types and provides helper functions needed to adapt
 *                 Consensus to the larger application.
 */
template <class Adaptor>
class Consensus
{
    using LedgerT = Adaptor::LedgerT;
    using TxSetT = Adaptor::TxSetT;
    using NodeIDT = Adaptor::NodeIDT;
    using TxT = TxSetT::Tx;
    using PeerPositionT = Adaptor::PeerPositionT;
    using ProposalT = ConsensusProposal<NodeIDT, typename LedgerT::ID, typename TxSetT::ID>;

    using Result = ConsensusResult<Adaptor>;

    // Helper class to ensure adaptor is notified whenever the ConsensusMode
    // changes
    class MonitoredMode
    {
        ConsensusMode mode_;

    public:
        MonitoredMode(ConsensusMode m) : mode_{m}
        {
        }
        [[nodiscard]] ConsensusMode
        get() const
        {
            return mode_;
        }

        void
        set(ConsensusMode mode, Adaptor& a)
        {
            a.onModeChange(mode_, mode);
            mode_ = mode;
        }
    };

public:
    /**
     * Clock type for measuring time within the consensus code
     */
    using ClockType = beast::AbstractClock<std::chrono::steady_clock>;

    Consensus(Consensus&&) noexcept = default;

    /**
     * Constructor.
     *
     * @param clock The clock used to internally sample consensus progress
     * @param adaptor The instance of the adaptor class
     * @param j The journal to log debug output
     */
    Consensus(ClockType const& clock, Adaptor& adaptor, beast::Journal j);

    /**
     * Kick-off the next round of consensus.
     *
     * Called by the client code to start each round of consensus.
     *
     * @param now          The network adjusted time
     * @param prevLedgerID the ID of the last ledger
     * @param prevLedger   The last ledger
     * @param nowUntrusted ID of nodes that are newly untrusted this round
     * @param proposing    Whether we want to send proposals to peers this
     * round.
     * @param clog         log object to which to append
     *
     * @note @b prevLedgerID is not required to the ID of @b prevLedger since
     * the ID may be known locally before the contents of the ledger arrive
     */
    void
    startRound(
        NetClock::time_point const& now,
        LedgerT::ID const& prevLedgerID,
        LedgerT prevLedger,
        HashSet<NodeIDT> const& nowUntrusted,
        bool proposing,
        std::unique_ptr<std::stringstream> const& clog = {});

    /**
     * A peer has proposed a new position, adjust our tracking.
     *
     * @param now The network adjusted time
     * @param newProposal The new proposal from a peer
     * @return Whether we should do delayed relay of this proposal.
     */
    bool
    peerProposal(NetClock::time_point const& now, PeerPositionT const& newProposal);

    /**
     * Call periodically to drive consensus forward.
     *
     * @param now  The network adjusted time
     * @param clog log object to which to append
     */
    void
    timerEntry(
        NetClock::time_point const& now,
        std::unique_ptr<std::stringstream> const& clog = {});

    /**
     * Process a transaction set acquired from the network
     *
     * @param now The network adjusted time
     * @param txSet the transaction set
     */
    void
    gotTxSet(NetClock::time_point const& now, TxSetT const& txSet);

    /**
     * Simulate the consensus process without any network traffic.
     *
     * The end result, is that consensus begins and completes as if everyone
     * had agreed with whatever we propose.
     *
     * This function is only called from the rpc "ledger_accept" path with the
     * server in standalone mode and SHOULD NOT be used during the normal
     * consensus process.
     *
     * Simulate will call onForceAccept since clients are manually driving
     * consensus to the accept phase.
     *
     * @param now The current network adjusted time.
     * @param consensusDelay Duration to delay between closing and accepting the
     *                       ledger. Uses 100ms if unspecified.
     */
    void
    simulate(
        NetClock::time_point const& now,
        std::optional<std::chrono::milliseconds> consensusDelay);

    /**
     * Get the previous ledger ID.
     *
     * The previous ledger is the last ledger seen by the consensus code and
     * should correspond to the most recent validated ledger seen by this peer.
     *
     * @return ID of previous ledger
     */
    LedgerT::ID
    prevLedgerID() const
    {
        return prevLedgerID_;
    }

    [[nodiscard]] ConsensusPhase
    phase() const
    {
        return phase_;
    }

    /**
     * Get the Json state of the consensus process.
     *
     * Called by the consensus_info RPC.
     *
     * @param full True if verbose response desired.
     * @return     The Json state.
     */
    [[nodiscard]] json::Value
    getJson(bool full) const;

private:
    /**
     * Log why a round failed and the full consensus state, at error level.
     *
     * Each call logs the reason and a short summary. The first call in a
     * round also logs the full state: a summary, then each peer position,
     * acquired set and dispute on its own line, all starting with "Consensus
     * state for ledger", so the log's per-message size limit does not cut
     * off the per-validator votes. A round without close-time consensus can
     * fail again on each timer tick, and the full state is too large to log
     * each time.
     *
     * @param reason Why the round failed, such as "Consensus expired".
     */
    void
    logRoundFailure(std::string const& reason);

    void
    startRoundInternal(
        NetClock::time_point const& now,
        LedgerT::ID const& prevLedgerID,
        LedgerT const& prevLedger,
        ConsensusMode mode,
        std::unique_ptr<std::stringstream> const& clog,
        std::optional<ClockType::time_point> carriedFrom);

    // Change our view of the previous ledger
    void
    handleWrongLedger(LedgerT::ID const& lgrId, std::unique_ptr<std::stringstream> const& clog);

    /**
     * Check if our previous ledger matches the network's.
     *
     * If the previous ledger differs, we are no longer in sync with
     * the network and need to bow out/switch modes.
     */
    void
    checkLedger(std::unique_ptr<std::stringstream> const& clog);

    /**
     * If we radically changed our consensus context for some reason,
     * we need to replay recent proposals so that they're not lost.
     */
    void
    playbackProposals();

    /**
     * Handle a replayed or a new peer proposal.
     */
    bool
    peerProposalInternal(NetClock::time_point const& now, PeerPositionT const& newProposal);

    /**
     * Handle pre-close phase.
     *
     * In the pre-close phase, the ledger is open as we wait for new
     * transactions.  After enough time has elapsed, we will close the ledger,
     * switch to the establish phase and start the consensus process.
     */
    void
    phaseOpen(std::unique_ptr<std::stringstream> const& clog);

    /**
     * Handle establish phase.
     *
     * In the establish phase, the ledger has closed and we work with peers
     * to reach consensus. Update our position only on the timer, and in this
     * phase.
     *
     * If we have consensus, move to the accepted phase.
     */
    void
    phaseEstablish(std::unique_ptr<std::stringstream> const& clog);

    /**
     * Evaluate whether pausing increases likelihood of validation.
     *
     *  As a validator that has previously synced to the network, if our most
     *  recent locally-validated ledger did not also achieve
     *  full validation, then consider pausing for awhile based on
     *  the state of other validators.
     *
     *  Pausing may be beneficial in this situation if at least one validator
     *  is known to be on a sequence number earlier than ours. The minimum
     *  number of validators on the same sequence number does not guarantee
     *  consensus, and waiting for all validators may be too time-consuming.
     *  Therefore, a variable threshold is enacted based on the number
     *  of ledgers past network validation that we are on. For the first phase,
     *  the threshold is also the minimum required for quorum. For the last,
     *  no online validators can have a lower sequence number. For intermediate
     *  phases, the threshold is linear between the minimum required for
     *  quorum and 100%. For example, with 3 total phases and a quorum of
     *  80%, the 2nd phase would be 90%. Once the final phase is reached,
     *  if consensus still fails to occur, the cycle is begun again at phase 1.
     *
     * @return Whether to pause to wait for lagging proposers.
     */
    [[nodiscard]] bool
    shouldPause(std::unique_ptr<std::stringstream> const& clog) const;

    // Close the open ledger and establish initial position.
    void
    closeLedger(std::unique_ptr<std::stringstream> const& clog);

    // Adjust our positions to try to agree with other validators. Only a new
    // avalanche round advances the rounds each dispute has lasted.
    void
    updateOurPositions(bool newRound, std::unique_ptr<std::stringstream> const& clog);

    // Advance the avalanche by the round's elapsed time (fastRounds off).
    void
    advanceAvalancheByTime(
        std::chrono::milliseconds roundTime,
        std::unique_ptr<std::stringstream> const& clog);

    // Advance the avalanche by exchange rounds (fastRounds on); returns whether a round started.
    bool
    advanceAvalancheByRounds(std::unique_ptr<std::stringstream> const& clog);

    // The median proposal sequence of the current peer positions and ours.
    [[nodiscard]] std::uint32_t
    medianProposeSeq() const;

    bool
    haveConsensus(std::unique_ptr<std::stringstream> const& clog);

    // Peer positions that agree and disagree with our position.
    [[nodiscard]] std::pair<std::size_t, std::size_t>
    countAgreement() const;

    // Whether our position has the consensus percentage, ignoring every wait.
    [[nodiscard]] bool
    agreementReached() const;

    // Whether every proposer of the previous round has a position this round.
    [[nodiscard]] bool
    prevProposersPresent() const;

    // Whether establish may end before ledgerMinConsensus; never without fastRounds.
    [[nodiscard]] bool
    minConsensusWaived() const;

    // Create disputes between our position and the provided one.
    void
    createDisputes(TxSetT const& o, std::unique_ptr<std::stringstream> const& clog = {});

    // Update our disputes given that this node has adopted a new position.
    // Will call createDisputes as needed.
    void
    updateDisputes(NodeIDT const& node, TxSetT const& other);

    /**
     * With ConsensusParms::observerAdopt, a node that is not proposing takes `txSet` as its
     * position when at least minConsensusPct percent of the proposers hold it, keeping its close
     * time, and compares the peer positions again so no dispute is against `txSet`.
     *
     * @return whether our position became `txSet`.
     */
    bool
    adoptPeerSet(TxSetT const& txSet);

    // Revoke our outstanding proposal, if any, and cease proposing
    // until this round ends.
    void
    leaveConsensus(std::unique_ptr<std::stringstream> const& clog);

    // The rounded or effective close time estimate from a proposer
    [[nodiscard]] NetClock::time_point
    asCloseTime(NetClock::time_point raw) const;

private:
    Adaptor& adaptor_;

    ConsensusPhase phase_{ConsensusPhase::Accepted};
    MonitoredMode mode_{ConsensusMode::Observing};
    bool firstRound_ = true;
    bool haveCloseTimeConsensus_ = false;
    bool loggedFullState_ = false;

    ClockType const& clock_;

    // How far consensus convergence has come, as the completed avalanche
    // rounds over the rounds we expect it to take, in percent.
    int convergePercent_{0};

    // Avalanche rounds completed in this establish phase
    std::size_t avalancheRounds_ = 0;

    // The median proposal sequence when the current avalanche round started
    std::uint32_t avalancheRoundSeq_ = 0;

    // When the current avalanche round started
    ClockType::time_point avalancheRoundStart_;

    // How long has this round been open
    ConsensusTimer openTime_;

    // Whether this round's close may wait for input its position lacks
    bool closeMayWait_ = false;

    // When the close first waited for input its position lacked
    std::optional<ClockType::time_point> closeWaitStart_;

    // When the last round this node accepted reached consensus, and that round's previous ledger
    std::optional<std::pair<ClockType::time_point, typename LedgerT::ID>> accepted_;

    // Whether this round, open since the previous consensus, still waits for more than half of the
    // previous proposers to build the previous ledger
    bool awaitingBuilds_ = false;

    NetClock::duration closeResolution_ = kLedgerDefaultTimeResolution;

    ConsensusParms::AvalancheState closeTimeAvalancheState_ = ConsensusParms::AvalancheState::Init;

    // Time it took for the last consensus round to converge
    std::chrono::milliseconds prevRoundTime_{};

    //-------------------------------------------------------------------------
    // Network time measurements of consensus progress

    // The current network adjusted time.  This is the network time the
    // ledger would close if it closed now
    NetClock::time_point now_;
    NetClock::time_point prevCloseTime_;

    //-------------------------------------------------------------------------
    // Non-peer (self) consensus data

    // Last validated ledger ID provided to consensus
    LedgerT::ID prevLedgerID_;
    // Last validated ledger seen by consensus
    LedgerT previousLedger_;

    // Transaction Sets, indexed by hash of transaction tree
    HashMap<typename TxSetT::ID, TxSetT const> acquired_;

    std::optional<Result> result_;
    ConsensusCloseTimes rawCloseTimes_;

    // The number of avalanche rounds where none of our peers have changed
    // any votes on disputed transactions.
    std::size_t peerUnchangedCounter_ = 0;

    // The number of avalanche rounds in this establish phase
    std::size_t establishCounter_ = 0;

    // The number of calls to phaseEstablish in this establish phase
    std::size_t establishChecks_ = 0;

    // The last wait that held back a round whose position already had agreement
    std::optional<ConsensusEstablishEnd> establishWait_;

    //-------------------------------------------------------------------------
    // Peer related consensus data

    // Peer proposed positions for the current round
    HashMap<NodeIDT, PeerPositionT> currPeerPositions_;

    // Recently received peer positions, available when transitioning between
    // ledgers or rounds
    HashMap<NodeIDT, std::deque<PeerPositionT>> recentPeerPositions_;

    // The number of proposers who participated in the last consensus round
    std::size_t prevProposers_ = 0;

    // The proposers who participated in the last consensus round
    HashSet<NodeIDT> prevProposerIds_;

    // nodes that have bowed out of this consensus process
    HashSet<NodeIDT> deadNodes_;

    // Journal for debugging
    beast::Journal const j_;
};

template <class Adaptor>
Consensus<Adaptor>::Consensus(ClockType const& clock, Adaptor& adaptor, beast::Journal journal)
    : adaptor_(adaptor), clock_(clock), j_{journal}
{
    JLOG(j_.debug()) << "Creating consensus object";
}

template <class Adaptor>
void
Consensus<Adaptor>::startRound(
    NetClock::time_point const& now,
    LedgerT::ID const& prevLedgerID,
    LedgerT prevLedger,
    HashSet<NodeIDT> const& nowUntrusted,
    bool proposing,
    std::unique_ptr<std::stringstream> const& clog)
{
    if (firstRound_)
    {
        // take our initial view of closeTime_ from the seed ledger
        prevRoundTime_ = adaptor_.parms().ledgerIdleInterval;
        prevCloseTime_ = prevLedger.closeTime();
        firstRound_ = false;
    }
    else
    {
        prevCloseTime_ = rawCloseTimes_.self;
    }

    for (NodeIDT const& n : nowUntrusted)
    {
        recentPeerPositions_.erase(n);
        prevProposerIds_.erase(n);
    }

    ConsensusMode startMode = proposing ? ConsensusMode::Proposing : ConsensusMode::Observing;

    // We were handed the wrong ledger
    if (prevLedger.id() != prevLedgerID)
    {
        // try to acquire the correct one
        if (auto newLedger = adaptor_.acquireLedger(prevLedgerID))
        {
            prevLedger = *newLedger;
        }
        else  // Unable to acquire the correct ledger
        {
            startMode = ConsensusMode::WrongLedger;
            JLOG(j_.info()) << "Entering consensus with: " << previousLedger_.id();
            JLOG(j_.info()) << "Correct LCL is: " << prevLedgerID;
        }
    }

    // With fastRounds, a round on the ledger just accepted counts as open from that consensus.
    auto const carriedFrom = adaptor_.parms().fastRounds && accepted_ &&
            startMode != ConsensusMode::WrongLedger && prevLedger.parentID() == accepted_->second
        ? std::optional{accepted_->first}
        : std::nullopt;
    accepted_.reset();
    startRoundInternal(now, prevLedgerID, prevLedger, startMode, clog, carriedFrom);
}
template <class Adaptor>
void
Consensus<Adaptor>::startRoundInternal(
    NetClock::time_point const& now,
    LedgerT::ID const& prevLedgerID,
    LedgerT const& prevLedger,
    ConsensusMode mode,
    std::unique_ptr<std::stringstream> const& clog,
    std::optional<ClockType::time_point> carriedFrom)
{
    phase_ = ConsensusPhase::Open;
    JLOG(j_.debug()) << "transitioned to ConsensusPhase::Open ";
    CLOG(clog) << "startRoundInternal transitioned to ConsensusPhase::Open, "
                  "previous ledgerID: "
               << prevLedgerID << ", seq: " << prevLedger.seq() << ". ";
    mode_.set(mode, adaptor_);
    now_ = now;
    prevLedgerID_ = prevLedgerID;
    previousLedger_ = prevLedger;
    result_.reset();
    convergePercent_ = 0;
    closeTimeAvalancheState_ = ConsensusParms::AvalancheState::Init;
    haveCloseTimeConsensus_ = false;
    loggedFullState_ = false;
    auto const started = clock_.now();
    openTime_.reset(carriedFrom.value_or(started));
    openTime_.tick(started);
    awaitingBuilds_ = carriedFrom.has_value();
    closeWaitStart_.reset();
    currPeerPositions_.clear();
    acquired_.clear();
    rawCloseTimes_.peers.clear();
    rawCloseTimes_.self = {};
    deadNodes_.clear();

    closeResolution_ = getNextLedgerTimeResolution(
        previousLedger_.closeTimeResolution(),
        previousLedger_.closeAgree(),
        previousLedger_.seq() + typename LedgerT::Seq{1});

    playbackProposals();
    CLOG(clog) << "number of peer proposals,previous proposers: " << currPeerPositions_.size()
               << ',' << prevProposers_ << ". ";
    // A round behind most proposers closes without waiting; one open long enough checks at once.
    closeMayWait_ = currPeerPositions_.size() <= (prevProposers_ / 2);
    if (!closeMayWait_ ||
        (adaptor_.parms().fastRounds && openTime_.read() >= adaptor_.parms().ledgerMinOpen))
    {
        CLOG(clog) << "consider closing the ledger immediately. ";
        timerEntry(now_, clog);
    }
}

template <class Adaptor>
bool
Consensus<Adaptor>::peerProposal(NetClock::time_point const& now, PeerPositionT const& newPeerPos)
{
    JLOG(j_.debug()) << "PROPOSAL " << newPeerPos.render();
    auto const& peerID = newPeerPos.proposal().nodeID();

    // Always need to store recent positions
    {
        auto& props = recentPeerPositions_[peerID];

        if (props.size() >= 10)
            props.pop_front();

        props.push_back(newPeerPos);
    }
    return peerProposalInternal(now, newPeerPos);
}

template <class Adaptor>
bool
Consensus<Adaptor>::peerProposalInternal(
    NetClock::time_point const& now,
    PeerPositionT const& newPeerPos)
{
    // Nothing to do for now if we are currently working on a ledger
    if (phase_ == ConsensusPhase::Accepted)
        return false;

    now_ = now;

    auto const& newPeerProp = newPeerPos.proposal();

    if (newPeerProp.prevLedger() != prevLedgerID_)
    {
        JLOG(j_.debug()) << "Got proposal for " << newPeerProp.prevLedger() << " but we are on "
                         << prevLedgerID_;
        return false;
    }

    auto const& peerID = newPeerProp.nodeID();

    if (deadNodes_.find(peerID) != deadNodes_.end())
    {
        JLOG(j_.info()) << "Position from dead node: " << peerID;
        return false;
    }

    {
        // update current position
        auto const peerPosIt = currPeerPositions_.find(peerID);

        if (peerPosIt != currPeerPositions_.end())
        {
            if (newPeerProp.proposeSeq() <= peerPosIt->second.proposal().proposeSeq())
            {
                return false;
            }
        }

        if (newPeerProp.isBowOut())
        {
            JLOG(j_.info()) << "Peer " << peerID << " bows out";
            if (result_)
            {
                for (auto& it : result_->disputes)
                    it.second.unVote(peerID);
            }
            if (peerPosIt != currPeerPositions_.end())
                currPeerPositions_.erase(peerID);
            deadNodes_.insert(peerID);

            return true;
        }

        if (peerPosIt != currPeerPositions_.end())
        {
            peerPosIt->second = newPeerPos;
        }
        else
        {
            currPeerPositions_.emplace(peerID, newPeerPos);
        }
    }

    if (newPeerProp.isInitial())
    {
        // Record the close time estimate
        JLOG(j_.trace()) << "Peer reports close time as "
                         << newPeerProp.closeTime().time_since_epoch().count();
        ++rawCloseTimes_.peers[newPeerProp.closeTime()];
    }

    JLOG(j_.trace()) << "Processing peer proposal " << newPeerProp.proposeSeq() << "/"
                     << newPeerProp.position();

    {
        auto const ait = acquired_.find(newPeerProp.position());
        if (ait == acquired_.end())
        {
            // acquireTxSet will return the set if it is available, or
            // spawn a request for it and return nullopt/nullptr.  It will call
            // gotTxSet once it arrives
            if (auto set = adaptor_.acquireTxSet(newPeerProp.position()))
            {
                gotTxSet(now_, *set);
            }
            else
            {
                JLOG(j_.debug()) << "Don't have tx set for peer";
            }
        }
        else if (result_ && !adoptPeerSet(ait->second))
        {
            updateDisputes(newPeerProp.nodeID(), ait->second);
        }
    }

    return true;
}

template <class Adaptor>
void
Consensus<Adaptor>::timerEntry(
    NetClock::time_point const& now,
    std::unique_ptr<std::stringstream> const& clog)
{
    CLOG(clog) << "Consensus<Adaptor>::timerEntry. ";
    // Nothing to do if we are currently working on a ledger
    if (phase_ == ConsensusPhase::Accepted)
    {
        CLOG(clog) << "Nothing to do during accepted phase. ";
        return;
    }

    now_ = now;
    CLOG(clog) << "Set network adjusted time to " << to_string(now) << ". ";

    // Check we are on the proper ledger (this may change phase_)
    auto const phaseOrig = phase_;
    CLOG(clog) << "Phase " << to_string(phaseOrig) << ". ";
    checkLedger(clog);
    if (phaseOrig != phase_)
    {
        CLOG(clog) << "Changed phase to << " << to_string(phase_) << ". ";
    }

    if (phase_ == ConsensusPhase::Open)
    {
        phaseOpen(clog);
    }
    else if (phase_ == ConsensusPhase::Establish)
    {
        phaseEstablish(clog);
    }
    CLOG(clog) << "timerEntry finishing in phase " << to_string(phase_) << ". ";
}

template <class Adaptor>
void
Consensus<Adaptor>::gotTxSet(NetClock::time_point const& now, TxSetT const& txSet)
{
    // Nothing to do if we've finished work on a ledger
    if (phase_ == ConsensusPhase::Accepted)
        return;

    now_ = now;

    auto id = txSet.id();

    // If we've already processed this transaction set since requesting
    // it from the network, there is nothing to do now
    if (!acquired_.emplace(id, txSet).second)
        return;

    if (!result_)
    {
        JLOG(j_.debug()) << "Not creating disputes: no position yet.";
    }
    else
    {
        // Our position is added to acquired_ as soon as we create it,
        // so this txSet must differ
        XRPL_ASSERT(
            id != result_->position.position(),
            "xrpl::Consensus::gotTxSet : updated transaction set");
        if (adoptPeerSet(txSet))
            return;
        bool any = false;
        for (auto const& [nodeId, peerPos] : currPeerPositions_)
        {
            if (peerPos.proposal().position() == id)
            {
                updateDisputes(nodeId, txSet);
                any = true;
            }
        }

        if (!any)
        {
            JLOG(j_.warn()) << "By the time we got " << id << " no peers were proposing it";
        }
    }
}

template <class Adaptor>
void
Consensus<Adaptor>::simulate(
    NetClock::time_point const& now,
    std::optional<std::chrono::milliseconds> consensusDelay)
{
    using namespace std::chrono_literals;
    JLOG(j_.info()) << "Simulating consensus";
    now_ = now;
    closeLedger({});
    // NOLINTBEGIN(bugprone-unchecked-optional-access) closeLedger sets result_
    result_->roundTime.tick(consensusDelay.value_or(100ms));
    result_->proposers = prevProposers_ = currPeerPositions_.size();
    prevProposerIds_.clear();
    for (auto const& [nodeId, _] : currPeerPositions_)
        prevProposerIds_.insert(nodeId);
    prevRoundTime_ = result_->roundTime.read();
    phase_ = ConsensusPhase::Accepted;
    adaptor_.onForceAccept(
        *result_, previousLedger_, closeResolution_, rawCloseTimes_, mode_.get(), getJson(true));
    // NOLINTEND(bugprone-unchecked-optional-access)
    JLOG(j_.info()) << "Simulation complete";
}

template <class Adaptor>
json::Value
Consensus<Adaptor>::getJson(bool full) const
{
    using std::to_string;
    using Int = json::Value::Int;

    json::Value ret(json::ValueType::Object);

    ret["proposing"] = (mode_.get() == ConsensusMode::Proposing);
    ret["proposers"] = static_cast<int>(currPeerPositions_.size());

    if (mode_.get() != ConsensusMode::WrongLedger)
    {
        ret["synched"] = true;
        ret["ledger_seq"] = static_cast<std::uint32_t>(previousLedger_.seq()) + 1;
        ret["close_granularity"] = static_cast<Int>(closeResolution_.count());
    }
    else
    {
        ret["synched"] = false;
    }

    ret["phase"] = to_string(phase_);

    if (result_ && !result_->disputes.empty() && !full)
        ret["disputes"] = static_cast<Int>(result_->disputes.size());

    if (result_)
        ret["our_position"] = result_->position.getJson();

    if (full)
    {
        if (result_)
            ret["current_ms"] = static_cast<Int>(result_->roundTime.read().count());
        ret["converge_percent"] = convergePercent_;
        ret["close_resolution"] = static_cast<Int>(closeResolution_.count());
        ret["have_time_consensus"] = haveCloseTimeConsensus_;
        ret["previous_proposers"] = static_cast<Int>(prevProposers_);
        ret["previous_mseconds"] = static_cast<Int>(prevRoundTime_.count());

        if (!currPeerPositions_.empty())
        {
            json::Value ppj(json::ValueType::Object);

            for (auto const& [nodeId, peerPos] : currPeerPositions_)
            {
                ppj[to_string(nodeId)] = peerPos.getJson();
            }
            ret["peer_positions"] = std::move(ppj);
        }

        if (!acquired_.empty())
        {
            json::Value acq(json::ValueType::Array);
            for (auto const& at : acquired_)
            {
                acq.append(to_string(at.first));
            }
            ret["acquired"] = std::move(acq);
        }

        if (result_ && !result_->disputes.empty())
        {
            json::Value dsj(json::ValueType::Object);
            for (auto const& [txId, dispute] : result_->disputes)
            {
                dsj[to_string(txId)] = dispute.getJson();
            }
            ret["disputes"] = std::move(dsj);
        }

        if (!rawCloseTimes_.peers.empty())
        {
            json::Value ctj(json::ValueType::Object);
            for (auto const& ct : rawCloseTimes_.peers)
            {
                ctj[std::to_string(ct.first.time_since_epoch().count())] = ct.second;
            }
            ret["close_times"] = std::move(ctj);
        }

        if (!deadNodes_.empty())
        {
            json::Value dnj(json::ValueType::Array);
            for (auto const& dn : deadNodes_)
            {
                dnj.append(to_string(dn));
            }
            ret["dead_nodes"] = std::move(dnj);
        }
    }

    return ret;
}

template <class Adaptor>
void
Consensus<Adaptor>::logRoundFailure(std::string const& reason)
{
    using std::to_string;

    auto const seq = to_string(static_cast<std::uint32_t>(previousLedger_.seq()) + 1);
    JLOG(j_.error()) << reason << " for ledger " << seq << ". " << json::Compact{getJson(false)};

    if (std::exchange(loggedFullState_, true))
        return;

    auto const header = "Consensus state for ledger " + seq;

    // One line per entry: with hundreds of disputes, the whole state is far
    // over the log's 12 KB per-message limit.
    auto summary = getJson(true);
    summary.removeMember("peer_positions");
    summary.removeMember("acquired");
    summary.removeMember("disputes");
    JLOG(j_.error()) << header << " summary " << json::Compact{std::move(summary)};

    for (auto const& [nodeId, peerPos] : currPeerPositions_)
    {
        JLOG(j_.error()) << header << " peer_position " << to_string(nodeId) << " "
                         << json::Compact{peerPos.getJson()};
    }

    for (auto const& at : acquired_)
        JLOG(j_.error()) << header << " acquired " << to_string(at.first);

    if (result_)
    {
        for (auto const& [txId, dispute] : result_->disputes)
        {
            JLOG(j_.error()) << header << " dispute " << to_string(txId) << " "
                             << json::Compact{dispute.getJson()};
        }
    }
}

// Handle a change in the prior ledger during a consensus round
template <class Adaptor>
void
Consensus<Adaptor>::handleWrongLedger(
    LedgerT::ID const& lgrId,
    std::unique_ptr<std::stringstream> const& clog)
{
    CLOG(clog) << "handleWrongLedger. ";
    XRPL_ASSERT(
        lgrId != prevLedgerID_ || previousLedger_.id() != lgrId,
        "xrpl::Consensus::handleWrongLedger : have wrong ledger");

    // Stop proposing because we are out of sync
    leaveConsensus(clog);

    // First time switching to this ledger
    if (prevLedgerID_ != lgrId)
    {
        prevLedgerID_ = lgrId;

        // Clear out state
        if (result_)
        {
            result_->disputes.clear();
            result_->compares.clear();
        }

        currPeerPositions_.clear();
        rawCloseTimes_.peers.clear();
        deadNodes_.clear();

        // Get back in sync, this will also recreate disputes
        playbackProposals();
    }

    if (previousLedger_.id() == prevLedgerID_)
    {
        CLOG(clog) << "previousLedger_.id() == prevLeverID_ " << prevLedgerID_ << ". ";
        return;
    }

    // we need to switch the ledger we're working from
    if (auto newLedger = adaptor_.acquireLedger(prevLedgerID_))
    {
        JLOG(j_.info()) << "Have the consensus ledger " << prevLedgerID_;
        CLOG(clog) << "Have the consensus ledger " << prevLedgerID_ << ". ";
        startRoundInternal(
            now_, lgrId, *newLedger, ConsensusMode::SwitchedLedger, clog, std::nullopt);
    }
    else
    {
        CLOG(clog) << "Still on wrong ledger. ";
        mode_.set(ConsensusMode::WrongLedger, adaptor_);
    }
}

template <class Adaptor>
void
Consensus<Adaptor>::checkLedger(std::unique_ptr<std::stringstream> const& clog)
{
    CLOG(clog) << "checkLedger. ";

    auto const netLgr = adaptor_.getPrevLedger(prevLedgerID_, previousLedger_, mode_.get());
    CLOG(clog) << "network ledgerid " << netLgr << ",  "
               << "previous ledger " << prevLedgerID_ << ". ";

    if (netLgr != prevLedgerID_)
    {
        std::stringstream ss;
        ss << "View of consensus changed during " << to_string(phase_)
           << " mode=" << to_string(mode_.get()) << ", " << prevLedgerID_ << " to " << netLgr
           << ", " << json::Compact{previousLedger_.getJson()} << ". ";
        JLOG(j_.warn()) << ss.str();
        CLOG(clog) << ss.str();
        CLOG(clog) << "State on consensus change " << json::Compact{getJson(true)} << ". ";
        handleWrongLedger(netLgr, clog);
    }
    else if (previousLedger_.id() != prevLedgerID_)
    {
        CLOG(clog) << "previousLedger_.id() != prevLedgerID_: " << previousLedger_.id() << ','
                   << to_string(prevLedgerID_) << ". ";
        handleWrongLedger(netLgr, clog);
    }
}

template <class Adaptor>
void
Consensus<Adaptor>::playbackProposals()
{
    for (auto const& it : recentPeerPositions_)
    {
        for (auto const& pos : it.second)
        {
            if (pos.proposal().prevLedger() == prevLedgerID_)
            {
                if (peerProposalInternal(now_, pos))
                    adaptor_.share(pos);
            }
        }
    }
}

template <class Adaptor>
void
Consensus<Adaptor>::phaseOpen(std::unique_ptr<std::stringstream> const& clog)
{
    CLOG(clog) << "phaseOpen. ";
    using namespace std::chrono;

    // it is shortly before ledger close time
    bool const anyTransactions = adaptor_.hasOpenTransactions();
    auto const proposersClosed = currPeerPositions_.size();
    auto const proposersValidated = adaptor_.proposersValidated(prevLedgerID_);

    openTime_.tick(clock_.now());

    // A round open since the previous consensus waits until more than half of the previous
    // proposers have built the previous ledger, so its position holds the batches theirs will;
    // ledgerMaxConsensus bounds this pause for laggards.
    if (awaitingBuilds_)
    {
        if (prevProposers_ > 0 &&
            std::max(proposersClosed, proposersValidated) <= prevProposers_ / 2 &&
            openTime_.read() < adaptor_.parms().ledgerMaxConsensus)
        {
            CLOG(clog) << "not closing until most previous proposers built the previous ledger. ";
            return;
        }
        awaitingBuilds_ = false;
    }

    // This computes how long since last ledger's close time
    milliseconds sinceClose;
    {
        auto const mode = mode_.get();
        bool const closeAgree = previousLedger_.closeAgree();
        auto const prevCloseTime = previousLedger_.closeTime();
        auto const prevParentCloseTimePlus1 = previousLedger_.parentCloseTime() + 1s;
        bool const previousCloseCorrect = (mode != ConsensusMode::WrongLedger) && closeAgree &&
            (prevCloseTime != prevParentCloseTimePlus1);

        auto const lastCloseTime = previousCloseCorrect
            ? prevCloseTime    // use consensus timing
            : prevCloseTime_;  // use the time we saw internally

        if (now_ >= lastCloseTime)
        {
            sinceClose = duration_cast<milliseconds>(now_ - lastCloseTime);
        }
        else
        {
            sinceClose = -duration_cast<milliseconds>(lastCloseTime - now_);
        }
        CLOG(clog) << "calculating how long since last ledger's close time "
                      "based on mode : "
                   << to_string(mode) << ", previous closeAgree: " << closeAgree
                   << ", previous close time: " << to_string(prevCloseTime)
                   << ", previous parent close time + 1s: " << to_string(prevParentCloseTimePlus1)
                   << ", previous close time seen internally: " << to_string(prevCloseTime_)
                   << ", last close time: " << to_string(lastCloseTime)
                   << ", since close: " << sinceClose.count() << ". ";
    }

    auto const idleInterval = std::max<milliseconds>(
        adaptor_.parms().ledgerIdleInterval, 2 * previousLedger_.closeTimeResolution());
    CLOG(clog) << "idle interval set to " << idleInterval.count() << "ms based on "
               << "ledgerIDLE_INTERVAL: " << adaptor_.parms().ledgerIdleInterval.count()
               << ", previous ledger close time resolution: "
               << previousLedger_.closeTimeResolution().count() << "ms. ";

    // Decide if we should close the ledger
    if (auto const reason = shouldCloseLedger(
            anyTransactions,
            prevProposers_,
            proposersClosed,
            proposersValidated,
            prevRoundTime_,
            sinceClose,
            openTime_.read(),
            idleInterval,
            adaptor_.parms(),
            j_,
            clog))
    {
        // The close waits a bounded time for input its position lacks.
        auto const now = clock_.now();
        if (closeMayWait_ && adaptor_.positionPending(previousLedger_))
        {
            if (!closeWaitStart_)
                closeWaitStart_ = now;
            if (now - *closeWaitStart_ < adaptor_.parms().ledgerMaxCloseWait)
            {
                CLOG(clog) << "close waits for position input. ";
                return;
            }
        }
        CLOG(clog) << "closing ledger. ";
        closeLedger(clog);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) closeLedger sets result_
        result_->stats.openEnd = *reason;
    }
}

template <class Adaptor>
bool
Consensus<Adaptor>::shouldPause(std::unique_ptr<std::stringstream> const& clog) const
{
    CLOG(clog) << "shouldPause? ";
    auto const& parms = adaptor_.parms();
    std::uint32_t const ahead(
        previousLedger_.seq() - std::min(adaptor_.getValidLedgerIndex(), previousLedger_.seq()));
    auto [quorum, trustedNodes] = adaptor_.getQuorumKeys();
    std::size_t const totalValidators = trustedNodes.size();
    std::size_t const laggards = adaptor_.getLaggards(previousLedger_.seq(), trustedNodes);
    std::size_t const offline = trustedNodes.size();

    std::stringstream vars;
    vars << " consensuslog (working seq: " << previousLedger_.seq() << ", "
         << "validated seq: " << adaptor_.getValidLedgerIndex() << ", "
         << "am validator: " << adaptor_.validator() << ", "
         << "have validated: " << adaptor_.haveValidated()
         << ", "
         // NOLINTBEGIN(bugprone-unchecked-optional-access) result_ is always set when shouldPause
         // is called (from phaseEstablish after assert)
         << "roundTime: " << result_->roundTime.read().count()
         << ", "
         // NOLINTEND(bugprone-unchecked-optional-access)
         << "max consensus time: " << parms.ledgerMaxConsensus.count() << ", "
         << "validators: " << totalValidators << ", "
         << "laggards: " << laggards << ", "
         << "offline: " << offline << ", "
         << "quorum: " << quorum << ")";

    if ((ahead == 0u) || (laggards == 0u) || (totalValidators == 0u) || !adaptor_.validator() ||
        !adaptor_.haveValidated() ||
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) result_ set as shouldPause called
        result_->roundTime.read() > parms.ledgerMaxConsensus)
    {
        j_.debug() << "not pausing (early)" << vars.str();
        CLOG(clog) << "Not pausing (early). ";
        return false;
    }

    bool willPause = false;

    /**
     * Maximum phase with distinct thresholds to determine how
     *  many validators must be on our same ledger sequence number.
     *  The threshold for the 1st (0) phase is >= the minimum number that
     *  can achieve quorum. Threshold for the maximum phase is 100%
     *  of all trusted validators. Progression from min to max phase is
     *  simply linear. If there are 5 phases (maxPausePhase = 4)
     *  and minimum quorum is 80%, then thresholds progress as follows:
     *  0: >=80%
     *  1: >=85%
     *  2: >=90%
     *  3: >=95%
     *  4: =100%
     */
    static constexpr std::size_t kMaxPausePhase = 4;

    /**
     * No particular threshold guarantees consensus. Lower thresholds
     * are easier to achieve than higher, but higher thresholds are
     * more likely to reach consensus. Cycle through the phases if
     * lack of synchronization continues.
     *
     * Current information indicates that no phase is likely to be intrinsically
     * better than any other: the lower the threshold, the less likely that
     * up-to-date nodes will be able to reach consensus without the laggards.
     * But the higher the threshold, the longer the likely resulting pause.
     * 100% is slightly less desirable in the long run because the potential
     * of a single dawdling peer to slow down everything else. So if we
     * accept that no phase is any better than any other phase, but that
     * all of them will potentially enable us to arrive at consensus, cycling
     * through them seems to be appropriate. Further, if we do reach the
     * point of having to cycle back around, then it's likely that something
     * else out of the scope of this delay mechanism is wrong with the
     * network.
     */
    std::size_t const phase = (ahead - 1) % (kMaxPausePhase + 1);

    // validators that remain after the getLaggards() function are considered
    // offline, and should be considered as laggards for purposes of
    // evaluating whether the threshold for non-laggards has been reached.
    switch (phase)
    {
        case 0:
            // Laggards and offline shouldn't preclude consensus.
            if (laggards + offline > totalValidators - quorum)
                willPause = true;
            break;
        case kMaxPausePhase:
            // No tolerance.
            willPause = true;
            break;
        default:
            // Ensure that sufficient validators are known to be not lagging.
            // Their sufficiently most recent validation sequence was equal to
            // or greater than our own.
            //
            // The threshold is the amount required for quorum plus
            // the proportion of the remainder based on number of intermediate
            // phases between 0 and max.
            float const nonLaggards = totalValidators - (laggards + offline);
            float const quorumRatio = static_cast<float>(quorum) / totalValidators;
            float const allowedDissent = 1.0f - quorumRatio;
            float const phaseFactor = static_cast<float>(phase) / kMaxPausePhase;

            if (nonLaggards / totalValidators < quorumRatio + (allowedDissent * phaseFactor))
            {
                willPause = true;
            }
    }

    if (willPause)
    {
        j_.warn() << "pausing" << vars.str();
        CLOG(clog) << "pausing " << vars.str() << ". ";
    }
    else
    {
        j_.debug() << "not pausing" << vars.str();
        CLOG(clog) << "not pausing. ";
    }
    return willPause;
}

template <class Adaptor>
void
Consensus<Adaptor>::phaseEstablish(std::unique_ptr<std::stringstream> const& clog)
{
    CLOG(clog) << "phaseEstablish. ";
    // can only establish consensus if we already took a stance
    XRPL_ASSERT(result_, "xrpl::Consensus::phaseEstablish : result is set");
    // NOLINTBEGIN(bugprone-unchecked-optional-access) assert above

    ++establishChecks_;

    using namespace std::chrono;
    ConsensusParms const& parms = adaptor_.parms();

    result_->roundTime.tick(clock_.now());
    result_->proposers = currPeerPositions_.size();

    // Without fastRounds every check advances the avalanche, by elapsed time.
    if (!parms.fastRounds)
        advanceAvalancheByTime(result_->roundTime.read(), clog);

    // Give everyone a chance to take an initial position, unless every
    // previous proposer already has one (see minConsensusWaived)
    if (result_->roundTime.read() < parms.ledgerMinConsensus && !minConsensusWaived())
    {
        CLOG(clog) << "ledgerMIN_CONSENSUS not reached: " << parms.ledgerMinConsensus.count()
                   << "ms. ";
        if (agreementReached())
            establishWait_ = ConsensusEstablishEnd::MinConsensusFloor;
        return;
    }

    // With fastRounds only a new position exchange round advances the avalanche.
    bool const newRound = !parms.fastRounds || advanceAvalancheByRounds(clog);

    updateOurPositions(newRound, clog);

    // Nothing to do if too many laggards or we don't have consensus.
    if (shouldPause(clog) || !haveConsensus(clog))
        return;

    if (!haveCloseTimeConsensus_)
    {
        JLOG(j_.info()) << "We have TX consensus but not CT consensus";
        CLOG(clog) << "We have TX consensus but not CT consensus. ";
        return;
    }

    JLOG(j_.info()) << "Converge cutoff (" << currPeerPositions_.size() << " participants)";
    CLOG(clog) << "Converge cutoff (" << currPeerPositions_.size()
               << " participants). Transitioned to ConsensusPhase::Accepted. ";
    adaptor_.updateOperatingMode(currPeerPositions_.size());
    auto& stats = result_->stats;
    stats.establishTime = result_->roundTime.read();
    stats.establishTicks = establishChecks_;
    stats.avalancheRounds = avalancheRounds_;
    stats.peerPositions = currPeerPositions_.size();
    stats.prevProposers = prevProposers_;
    stats.convergePercent = convergePercent_;
    stats.avalanche = closeTimeAvalancheState_;
    stats.avalanchePct = parms.avalancheCutoffs.at(closeTimeAvalancheState_).consensusPct;
    stats.closeTimeAgree = result_->position.closeTime() != NetClock::time_point{};
    stats.disputes = result_->disputes.size();
    prevProposers_ = currPeerPositions_.size();
    prevProposerIds_.clear();
    for (auto const& [nodeId, _] : currPeerPositions_)
        prevProposerIds_.insert(nodeId);
    prevRoundTime_ = result_->roundTime.read();
    phase_ = ConsensusPhase::Accepted;
    accepted_.emplace(clock_.now(), previousLedger_.id());
    JLOG(j_.debug()) << "transitioned to ConsensusPhase::Accepted";
    adaptor_.onAccept(
        *result_,
        previousLedger_,
        closeResolution_,
        rawCloseTimes_,
        mode_.get(),
        getJson(true),
        adaptor_.validating());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

template <class Adaptor>
void
Consensus<Adaptor>::closeLedger(std::unique_ptr<std::stringstream> const& clog)
{
    // We should not be closing if we already have a position
    XRPL_ASSERT(!result_, "xrpl::Consensus::closeLedger : result is not set");

    phase_ = ConsensusPhase::Establish;
    JLOG(j_.debug()) << "transitioned to ConsensusPhase::Establish";
    rawCloseTimes_.self = now_;
    peerUnchangedCounter_ = 0;
    establishCounter_ = 0;
    establishChecks_ = 0;
    avalancheRounds_ = 0;
    avalancheRoundSeq_ = 0;
    establishWait_.reset();

    result_.emplace(adaptor_.onClose(previousLedger_, now_, mode_.get()));
    result_->roundTime.reset(clock_.now());
    result_->stats.openTime = openTime_.read();
    if (closeWaitStart_)
    {
        result_->stats.closeWait =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock_.now() - *closeWaitStart_);
    }
    // Share the newly created transaction set if we haven't already
    // received it from a peer
    if (acquired_.emplace(result_->txns.id(), result_->txns).second)
        adaptor_.share(result_->txns);

    auto const mode = mode_.get();
    CLOG(clog) << "closeLedger transitioned to ConsensusPhase::Establish, mode: " << to_string(mode)
               << ", number of peer positions: " << currPeerPositions_.size() << ". ";
    if (mode == ConsensusMode::Proposing)
        adaptor_.propose(result_->position);

    // Create disputes with any peer positions we have transactions for, unless we adopt one
    for (auto const& pit : currPeerPositions_)
    {
        auto const& pos = pit.second.proposal().position();
        auto const it = acquired_.find(pos);
        if (it != acquired_.end() && !adoptPeerSet(it->second))
            createDisputes(it->second, clog);
    }
}

/**
 * How many of the participants must agree to reach a given threshold?
 *
 * Note that the number may not precisely yield the requested percentage.
 * For example, with with size = 5 and percent = 70, we return 3, but
 * 3 out of 5 works out to 60%. There are no security implications to
 * this.
 *
 * @param participants The number of participants (i.e. validators)
 * @param percent The percent that we want to reach
 *
 * @return the number of participants which must agree
 */
inline int
participantsNeeded(int participants, int percent)
{
    int const result = ((participants * percent) + (percent / 2)) / 100;

    return (result == 0) ? 1 : result;
}

template <class Adaptor>
void
Consensus<Adaptor>::advanceAvalancheByTime(
    std::chrono::milliseconds roundTime,
    std::unique_ptr<std::stringstream> const& clog)
{
    ConsensusParms const& parms = adaptor_.parms();
    ++peerUnchangedCounter_;
    ++establishCounter_;
    convergePercent_ = static_cast<int>(
        roundTime * 100 /
        std::max<std::chrono::milliseconds>(prevRoundTime_, parms.avMinConsensusTime));
    CLOG(clog) << "convergePercent_ " << convergePercent_
               << " is based on round duration so far: " << roundTime.count() << "ms, "
               << "previous round duration: " << prevRoundTime_.count() << "ms, "
               << "avMIN_CONSENSUS_TIME: " << parms.avMinConsensusTime.count() << "ms. ";
}

template <class Adaptor>
bool
Consensus<Adaptor>::advanceAvalancheByRounds(std::unique_ptr<std::stringstream> const& clog)
{
    auto const now = clock_.now();
    auto const seq = medianProposeSeq();
    bool const newRound = avalancheRounds_ == 0 || seq > avalancheRoundSeq_ ||
        now - avalancheRoundStart_ >= adaptor_.parms().avRoundTimeout;
    if (newRound)
    {
        ++avalancheRounds_;
        avalancheRoundSeq_ = std::max(avalancheRoundSeq_, seq);
        avalancheRoundStart_ = now;
        ++peerUnchangedCounter_;
        ++establishCounter_;
    }
    convergePercent_ = avalanchePercent(avalancheRounds_, adaptor_.parms());
    CLOG(clog) << "convergePercent_ " << convergePercent_ << " after " << avalancheRounds_
               << " avalanche rounds" << (newRound ? ", new round" : "") << ". ";
    return newRound;
}

template <class Adaptor>
std::uint32_t
Consensus<Adaptor>::medianProposeSeq() const
{
    std::vector<std::uint32_t> seqs;
    seqs.reserve(currPeerPositions_.size() + 1);
    for (auto const& [_, peerPos] : currPeerPositions_)
        seqs.push_back(peerPos.proposal().proposeSeq());
    if (result_ && mode_.get() == ConsensusMode::Proposing)
        seqs.push_back(result_->position.proposeSeq());
    if (seqs.empty())
        return 0;
    // The lower median, so one proposer cannot raise it alone.
    auto const mid = seqs.begin() + ((seqs.size() - 1) / 2);
    std::ranges::nth_element(seqs, mid);
    return *mid;
}

template <class Adaptor>
void
Consensus<Adaptor>::updateOurPositions(
    bool newRound,
    std::unique_ptr<std::stringstream> const& clog)
{
    // We must have a position if we are updating it
    XRPL_ASSERT(result_, "xrpl::Consensus::updateOurPositions : result is set");
    // NOLINTBEGIN(bugprone-unchecked-optional-access) assert above
    ConsensusParms const& parms = adaptor_.parms();

    // Compute a cutoff time
    auto const peerCutoff = now_ - parms.proposeFRESHNESS;
    auto const ourCutoff = now_ - parms.proposeINTERVAL;
    CLOG(clog) << "updateOurPositions. peerCutoff " << to_string(peerCutoff) << ", ourCutoff "
               << to_string(ourCutoff) << ". ";

    // Verify freshness of peer positions and compute close times
    std::map<NetClock::time_point, int> closeTimeVotes;
    {
        auto it = currPeerPositions_.begin();
        while (it != currPeerPositions_.end())
        {
            ProposalT const& peerProp = it->second.proposal();
            if (peerProp.isStale(peerCutoff))
            {
                // peer's proposal is stale, so remove it
                NodeIDT const& peerID = peerProp.nodeID();
                JLOG(j_.warn()) << "Removing stale proposal from " << peerID;
                for (auto& dt : result_->disputes)
                    dt.second.unVote(peerID);
                it = currPeerPositions_.erase(it);
            }
            else
            {
                // proposal is still fresh
                ++closeTimeVotes[asCloseTime(peerProp.closeTime())];
                ++it;
            }
        }
    }

    // This will stay unseated unless there are any changes
    std::optional<TxSetT> ourNewSet;

    // Update votes on disputed transactions
    {
        std::optional<typename TxSetT::MutableTxSet> mutableSet;
        // A required transaction is adopted once more than 100 - minConsensusPct * 3 / 4 percent
        // of the participants include it; those not heard from count as excluding it.
        bool const proposing = mode_.get() == ConsensusMode::Proposing;
        auto const participants =
            std::max(prevProposers_, currPeerPositions_.size()) + (proposing ? 1 : 0);
        auto const leftOutPct = 100 - (parms.minConsensusPct * 3 / 4);
        // Adoption ends at the late avalanche state, so a transaction some participants never
        // hold is voted on after it.
        bool const adopting = convergePercent_ <
            parms.avalancheCutoffs.at(ConsensusParms::AvalancheState::Late).consensusTime;
        for (auto& [txId, dispute] : result_->disputes)
        {
            // Adopt a required transaction once the share including it passes that bound.
            auto const including = static_cast<std::size_t>(dispute.yays()) +
                (proposing && dispute.getOurVote() ? 1 : 0);
            if (adopting && including * 100 > leftOutPct * participants &&
                adaptor_.mustInclude(previousLedger_, dispute.tx()))
            {
                if (!dispute.getOurVote())
                {
                    dispute.setOurVote(true);
                    if (!mutableSet)
                        mutableSet.emplace(result_->txns);
                    mutableSet->insert(dispute.tx());
                }
                continue;
            }

            // Because the threshold for inclusion increases,
            //  time can change our position on a dispute
            if (dispute.updateVote(
                    convergePercent_, mode_.get() == ConsensusMode::Proposing, parms, newRound))
            {
                if (!mutableSet)
                    mutableSet.emplace(result_->txns);

                if (dispute.getOurVote())
                {
                    // now a yes
                    mutableSet->insert(dispute.tx());
                }
                else
                {
                    // now a no
                    mutableSet->erase(txId);
                }
            }
        }

        if (mutableSet)
            ourNewSet.emplace(std::move(*mutableSet));
    }

    NetClock::time_point consensusCloseTime = {};
    haveCloseTimeConsensus_ = false;

    if (currPeerPositions_.empty())
    {
        // no other times
        haveCloseTimeConsensus_ = true;
        consensusCloseTime = asCloseTime(result_->position.closeTime());
    }
    else
    {
        // We don't track rounds for close time, so just pass 0s
        auto const [neededWeight, newState] =
            getNeededWeight(parms, closeTimeAvalancheState_, convergePercent_, 0, 0);
        if (newState)
            closeTimeAvalancheState_ = *newState;
        CLOG(clog) << "neededWeight " << neededWeight << ". ";

        int participants = currPeerPositions_.size();
        if (mode_.get() == ConsensusMode::Proposing)
        {
            ++closeTimeVotes[asCloseTime(result_->position.closeTime())];
            ++participants;
        }

        // Threshold for non-zero vote
        int threshVote = participantsNeeded(participants, neededWeight);

        // Threshold to declare consensus
        int const threshConsensus = participantsNeeded(participants, parms.avCtConsensusPct);

        std::stringstream ss;
        ss << "Proposers:" << currPeerPositions_.size() << " nw:" << neededWeight
           << " thrV:" << threshVote << " thrC:" << threshConsensus;
        JLOG(j_.info()) << ss.str();
        CLOG(clog) << ss.str();

        // Walk the votes highest-time first so that, among close times tied
        // for the most votes, the earliest wins. The smaller value is the
        // safer choice: without close-time consensus this round, the winner
        // only updates our position for the next proposal, and a too-early
        // time is bounded below by the prior ledger's close time. Only the
        // tie-break changes; the bin with the most votes still wins.
        for (auto const& [t, v] : std::views::reverse(closeTimeVotes))
        {
            JLOG(j_.debug()) << "CCTime: seq "
                             << static_cast<std::uint32_t>(previousLedger_.seq()) + 1 << ": "
                             << t.time_since_epoch().count() << " has " << v << ", " << threshVote
                             << " required";

            if (v >= threshVote)
            {
                // A close time has enough votes for us to try to agree
                consensusCloseTime = t;
                threshVote = v;

                if (threshVote >= threshConsensus)
                    haveCloseTimeConsensus_ = true;
            }
        }

        if (!haveCloseTimeConsensus_)
        {
            JLOG(j_.debug()) << "No CT consensus:"
                             << " Proposers:" << currPeerPositions_.size()
                             << " Mode:" << to_string(mode_.get()) << " Thresh:" << threshConsensus
                             << " Pos:" << consensusCloseTime.time_since_epoch().count();
            CLOG(clog) << "No close time consensus. ";
        }
    }

    if (!ourNewSet &&
        ((consensusCloseTime != asCloseTime(result_->position.closeTime())) ||
         result_->position.isStale(ourCutoff)))
    {
        // close time changed or our position is stale
        ourNewSet.emplace(result_->txns);
    }

    if (ourNewSet)
    {
        auto newID = ourNewSet->id();

        result_->txns = std::move(*ourNewSet);

        std::stringstream ss;
        ss << "Position change: CTime " << consensusCloseTime.time_since_epoch().count() << ", tx "
           << newID;
        JLOG(j_.info()) << ss.str();
        CLOG(clog) << ss.str();

        result_->position.changePosition(newID, consensusCloseTime, now_);

        // Share our new transaction set and update disputes
        // if we haven't already received it
        if (acquired_.emplace(newID, result_->txns).second)
        {
            if (!result_->position.isBowOut())
                adaptor_.share(result_->txns);

            for (auto const& [nodeId, peerPos] : currPeerPositions_)
            {
                ProposalT const& p = peerPos.proposal();
                if (p.position() == newID)
                    updateDisputes(nodeId, result_->txns);
            }
        }

        // Share our new position if we are still participating this round
        if (!result_->position.isBowOut() && (mode_.get() == ConsensusMode::Proposing))
        {
            adaptor_.propose(result_->position);
            ++result_->stats.positionUpdates;
        }
    }
    // NOLINTEND(bugprone-unchecked-optional-access)
}

template <class Adaptor>
bool
Consensus<Adaptor>::haveConsensus(std::unique_ptr<std::stringstream> const& clog)
{
    // Must have a stance if we are checking for consensus
    XRPL_ASSERT(result_, "xrpl::Consensus::haveConsensus : has result");
    // NOLINTBEGIN(bugprone-unchecked-optional-access) assert above

    auto const [agree, disagree] = countAgreement();
    auto const currentFinished = adaptor_.proposersFinished(previousLedger_, prevLedgerID_);

    JLOG(j_.debug()) << "Checking for TX consensus: agree=" << agree << ", disagree=" << disagree;

    ConsensusParms const& parms = adaptor_.parms();
    // Stalling is BAD. It means that we have a consensus on the close time, so
    // peers are talking, but we have disputed transactions that peers are
    // unable or unwilling to come to agreement on one way or the other.
    bool const stalled =
        haveCloseTimeConsensus_ && !result_->disputes.empty() &&
        std::ranges::all_of(result_->disputes, [this, &parms, &clog](auto const& dispute) {
            return dispute.second.stalled(
                parms, mode_.get() == ConsensusMode::Proposing, peerUnchangedCounter_, j_, clog);
        });
    if (stalled)
    {
        std::stringstream ss;
        ss << "Consensus detects as stalled with " << (agree + disagree) << "/" << prevProposers_
           << " proposers, and " << result_->disputes.size() << " stalled disputed transactions.";
        JLOG(j_.error()) << ss.str();
        CLOG(clog) << ss.str();
    }

    // Determine if we actually have consensus or not
    result_->state = checkConsensus(
        prevProposers_,
        agree + disagree,
        agree,
        currentFinished,
        prevRoundTime_,
        result_->roundTime.read(),
        stalled,
        minConsensusWaived(),
        parms,
        mode_.get() == ConsensusMode::Proposing,
        j_,
        clog);

    bool const proposing = mode_.get() == ConsensusMode::Proposing;
    if (result_->state == ConsensusState::No)
    {
        // Record whether the rule for missing proposers is what holds back agreement.
        if (agree + disagree < prevProposers_ * 3 / 4 &&
            checkConsensusReached(
                agree, agree + disagree, proposing, parms.minConsensusPct, false, false, {}))
            establishWait_ = ConsensusEstablishEnd::ThreeQuarterRule;
        CLOG(clog) << "No consensus. ";
        return false;
    }

    if (result_->state == ConsensusState::Yes)
    {
        if (stalled)
        {
            result_->stats.establishEnd = ConsensusEstablishEnd::Stalled;
        }
        else if (agree + disagree == 0)
        {
            result_->stats.establishEnd = ConsensusEstablishEnd::MaxConsensus;
        }
        else if (result_->roundTime.read() <= parms.ledgerMinConsensus)
        {
            // The positions the floor waits for were in, so it did not apply.
            result_->stats.establishEnd = ConsensusEstablishEnd::Consensus;
        }
        else
        {
            result_->stats.establishEnd = establishWait_.value_or(ConsensusEstablishEnd::Consensus);
        }
    }
    else if (result_->state == ConsensusState::MovedOn)
    {
        result_->stats.establishEnd = ConsensusEstablishEnd::MovedOn;
    }
    else
    {
        result_->stats.establishEnd = ConsensusEstablishEnd::Expired;
    }

    // Consensus has taken far too long. Drop out of the round.
    if (result_->state == ConsensusState::Expired)
    {
        static auto const kMinimumCounter = parms.avalancheCutoffs.size() * parms.avMinRounds;
        std::stringstream ss;
        if (establishCounter_ < kMinimumCounter)
        {
            // If each round of phaseEstablish takes a very long time, we may
            // "expire" before we've given consensus enough time at each
            // avalanche level to actually come to a consensus. In that case,
            // keep trying. This should only happen if there are an extremely
            // large number of disputes such that each round takes an inordinate
            // amount of time.

            ss << "Consensus time has expired in round " << establishCounter_
               << "; continue until round " << kMinimumCounter << ". "
               << json::Compact{getJson(false)};
            JLOG(j_.error()) << ss.str();
            CLOG(clog) << ss.str() << ". ";
            return false;
        }
        logRoundFailure("Consensus expired");
        CLOG(clog) << "Consensus expired. " << json::Compact{getJson(false)} << ". ";
        leaveConsensus(clog);
    }
    // There is consensus, but we need to track if the network moved on
    // without us.
    if (result_->state == ConsensusState::MovedOn)
    {
        logRoundFailure("Unable to reach consensus");
        CLOG(clog) << "Unable to reach consensus " << json::Compact{getJson(false)} << ". ";
    }

    CLOG(clog) << "Consensus has been reached. ";
    // NOLINTEND(bugprone-unchecked-optional-access)
    return true;
}

template <class Adaptor>
std::pair<std::size_t, std::size_t>
Consensus<Adaptor>::countAgreement() const
{
    XRPL_ASSERT(result_, "xrpl::Consensus::countAgreement : has result");
    // CHECKME: should possibly count unacquired TX sets as disagreeing
    std::size_t agree = 0;
    std::size_t disagree = 0;
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) assert above
    auto const ourPosition = result_->position.position();
    for (auto const& [nodeId, peerPos] : currPeerPositions_)
    {
        ProposalT const& peerProp = peerPos.proposal();
        if (peerProp.position() == ourPosition)
        {
            ++agree;
        }
        else
        {
            JLOG(j_.debug()) << "Proposal disagreement: Peer " << nodeId << " has "
                             << peerProp.position();
            ++disagree;
        }
    }
    return {agree, disagree};
}

template <class Adaptor>
bool
Consensus<Adaptor>::agreementReached() const
{
    auto const [agree, disagree] = countAgreement();
    return checkConsensusReached(
        agree,
        agree + disagree,
        mode_.get() == ConsensusMode::Proposing,
        adaptor_.parms().minConsensusPct,
        false,
        false,
        {});
}

template <class Adaptor>
bool
Consensus<Adaptor>::prevProposersPresent() const
{
    return !prevProposerIds_.empty() &&
        std::ranges::all_of(prevProposerIds_, [this](NodeIDT const& id) {
            return currPeerPositions_.contains(id);
        });
}

template <class Adaptor>
bool
Consensus<Adaptor>::minConsensusWaived() const
{
    // Without fastRounds ledgerMinConsensus always applies.
    if (!adaptor_.parms().fastRounds)
        return false;
    if (prevProposersPresent())
        return true;
    if (mode_.get() == ConsensusMode::Proposing)
        return false;
    // An observer waits for 3/4 of the larger of the proposers it saw and the trusted full
    // validations of prevLedgerID_.
    std::size_t const prevProposers =
        std::max(prevProposers_, adaptor_.proposersValidated(prevLedgerID_));
    return prevProposers > 0 && currPeerPositions_.size() >= prevProposers * 3 / 4;
}

template <class Adaptor>
void
Consensus<Adaptor>::leaveConsensus(std::unique_ptr<std::stringstream> const& clog)
{
    if (mode_.get() == ConsensusMode::Proposing)
    {
        if (result_ && !result_->position.isBowOut())
        {
            result_->position.bowOut(now_);
            adaptor_.propose(result_->position);
        }

        mode_.set(ConsensusMode::Observing, adaptor_);
        JLOG(j_.info()) << "Bowing out of consensus";
        CLOG(clog) << "Bowing out of consensus. ";
    }
}

template <class Adaptor>
void
Consensus<Adaptor>::createDisputes(TxSetT const& o, std::unique_ptr<std::stringstream> const& clog)
{
    // Cannot create disputes without our stance
    XRPL_ASSERT(result_, "xrpl::Consensus::createDisputes : result is set");
    // NOLINTBEGIN(bugprone-unchecked-optional-access) assert above

    // Only create disputes if this is a new set
    auto const emplaced = result_->compares.emplace(o.id()).second;
    CLOG(clog) << "createDisputes: new set? " << !emplaced << ". ";
    if (!emplaced)
        return;

    // Nothing to dispute if we agree
    if (result_->txns.id() == o.id())
    {
        CLOG(clog) << "both sets are identical. ";
        return;
    }

    CLOG(clog) << "comparing existing with new set: " << result_->txns.id() << ',' << o.id()
               << ". ";
    JLOG(j_.debug()) << "createDisputes " << result_->txns.id() << " to " << o.id();

    auto const differences = result_->txns.compare(o);

    int dc = 0;

    for (auto const& [txId, inThisSet] : differences)
    {
        ++dc;
        // create disputed transactions (from the ledger that has them)
        XRPL_ASSERT(
            (inThisSet && result_->txns.find(txId) && !o.find(txId)) ||
                (!inThisSet && !result_->txns.find(txId) && o.find(txId)),
            "xrpl::Consensus::createDisputes : has disputed transactions");

        TxT const tx = inThisSet ? result_->txns.find(txId) : o.find(txId);
        auto const txID = tx.id();

        if (result_->disputes.find(txID) != result_->disputes.end())
            continue;

        JLOG(j_.debug()) << "Transaction " << txID << " is disputed";

        typename Result::DisputeT dtx{
            tx,
            result_->txns.exists(txID),
            std::max(prevProposers_, currPeerPositions_.size()),
            j_,
        };

        // Update all of the available peer's votes on the disputed transaction
        for (auto const& [nodeId, peerPos] : currPeerPositions_)
        {
            ProposalT const& peerProp = peerPos.proposal();
            auto const cit = acquired_.find(peerProp.position());
            if (cit != acquired_.end() && dtx.setVote(nodeId, cit->second.exists(txID)))
                peerUnchangedCounter_ = 0;
        }
        adaptor_.share(dtx.tx());

        result_->disputes.emplace(txID, std::move(dtx));
    }
    JLOG(j_.debug()) << dc << " differences found";
    CLOG(clog) << "disputes: " << dc << ". ";
    // NOLINTEND(bugprone-unchecked-optional-access)
}

template <class Adaptor>
void
Consensus<Adaptor>::updateDisputes(NodeIDT const& node, TxSetT const& other)
{
    // Cannot updateDisputes without our stance
    XRPL_ASSERT(result_, "xrpl::Consensus::updateDisputes : result is set");
    // NOLINTBEGIN(bugprone-unchecked-optional-access) assert above

    // Ensure we have created disputes against this set if we haven't seen
    // it before
    if (result_->compares.find(other.id()) == result_->compares.end())
        createDisputes(other);

    for (auto& it : result_->disputes)
    {
        auto& d = it.second;
        if (d.setVote(node, other.exists(d.tx().id())))
            peerUnchangedCounter_ = 0;
    }
    // NOLINTEND(bugprone-unchecked-optional-access)
}

template <class Adaptor>
bool
Consensus<Adaptor>::adoptPeerSet(TxSetT const& txSet)
{
    ConsensusParms const& parms = adaptor_.parms();
    if (!parms.observerAdopt || !result_ || mode_.get() == ConsensusMode::Proposing ||
        result_->position.position() == txSet.id())
        return false;

    auto const holders = static_cast<std::size_t>(std::ranges::count_if(
        currPeerPositions_,
        [&txSet](auto const& peer) { return peer.second.proposal().position() == txSet.id(); }));
    auto const proposers = std::max(prevProposers_, currPeerPositions_.size());
    if (holders == 0 || holders * 100 < proposers * parms.minConsensusPct)
        return false;

    JLOG(j_.info()) << "Adopting " << txSet.id() << ", the position of " << holders << " of "
                    << proposers << " proposers";
    result_->txns = txSet;
    result_->position.changePosition(txSet.id(), result_->position.closeTime(), now_);
    // The disputes compared our previous position, so compare each peer position with this one.
    result_->disputes.clear();
    result_->compares.clear();
    for (auto const& [nodeId, peerPos] : currPeerPositions_)
    {
        auto const it = acquired_.find(peerPos.proposal().position());
        if (it != acquired_.end())
            updateDisputes(nodeId, it->second);
    }
    return true;
}

template <class Adaptor>
NetClock::time_point
Consensus<Adaptor>::asCloseTime(NetClock::time_point raw) const
{
    return roundCloseTime(raw, closeResolution_);
}

}  // namespace xrpl
