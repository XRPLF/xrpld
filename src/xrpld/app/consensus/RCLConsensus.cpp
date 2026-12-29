#include <xrpld/app/consensus/RCLConsensus.h>

#include <xrpld/app/consensus/RCLCxLedger.h>
#include <xrpld/app/consensus/RCLCxPeerPos.h>
#include <xrpld/app/consensus/RCLCxTx.h>
#include <xrpld/app/consensus/RCLValidations.h>
#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/InboundLedger.h>
#include <xrpld/app/ledger/InboundLedgers.h>
#include <xrpld/app/ledger/InboundTransactions.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/LocalTxs.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/misc/FeeVote.h>
#include <xrpld/app/misc/NegativeUNLVote.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/app/misc/ValidatorKeys.h>
#include <xrpld/app/misc/ValidatorList.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/TxBatchStore.h>
#include <xrpld/overlay/TxBatches.h>
#include <xrpld/overlay/predicates.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/contract.h>
#include <xrpl/basics/random.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/consensus/CensorshipDetector.h>
#include <xrpl/consensus/Consensus.h>
#include <xrpl/consensus/ConsensusTypes.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/crypto/csprng.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/json_writer.h>
#include <xrpl/ledger/AmendmentTable.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/LedgerTiming.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/View.h>
#include <xrpl/protocol/BuildInfo.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/RippleLedgerHash.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/tokens.h>
#include <xrpl/server/LoadFeeTrack.h>
#include <xrpl/server/Manifest.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace xrpl {

RCLConsensus::RCLConsensus(
    Application& app,
    std::unique_ptr<FeeVote>&& feeVote,
    LedgerMaster& ledgerMaster,
    LocalTxs& localTxs,
    InboundTransactions& inboundTransactions,
    Consensus<Adaptor>::ClockType const& clock,
    ValidatorKeys const& validatorKeys,
    beast::Journal journal)
    : adaptor_(
          app,
          std::move(feeVote),
          ledgerMaster,
          localTxs,
          inboundTransactions,
          validatorKeys,
          journal)
    , consensus_(clock, adaptor_, journal)
    , j_(journal)
{
}

RCLConsensus::Adaptor::Adaptor(
    Application& app,
    std::unique_ptr<FeeVote>&& feeVote,
    LedgerMaster& ledgerMaster,
    LocalTxs& localTxs,
    InboundTransactions& inboundTransactions,
    ValidatorKeys const& validatorKeys,
    beast::Journal journal)
    : app_(app)
    , feeVote_(std::move(feeVote))
    , ledgerMaster_(ledgerMaster)
    , localTxs_(localTxs)
    , inboundTransactions_{inboundTransactions}
    , j_(journal)
    , perfJ_(app.getJournal("Perf"))
    , validatorKeys_(validatorKeys)
    , valCookie_(1 + randInt(cryptoPrng(), std::numeric_limits<std::uint64_t>::max() - 1))
    , nUnlVote_(validatorKeys_.nodeID, j_)
{
    XRPL_ASSERT(valCookie_, "xrpl::RCLConsensus::Adaptor::Adaptor : nonzero cookie");
    parms_.fastRounds = app.config().consensusFastRounds;
    parms_.observerAdopt = app.config().consensusObserverAdopt;

    JLOG(j_.info()) << "Consensus engine started (cookie: " + std::to_string(valCookie_) + ")";

    if (validatorKeys_.nodeID != beast::kZero && validatorKeys_.keys)
    {
        JLOG(j_.info()) << "Validator identity: "
                        << toBase58(TokenType::NodePublic, validatorKeys_.keys->masterPublicKey);

        if (validatorKeys_.keys->masterPublicKey != validatorKeys_.keys->publicKey)
        {
            JLOG(j_.debug()) << "Validator ephemeral signing key: "
                             << toBase58(TokenType::NodePublic, validatorKeys_.keys->publicKey)
                             << " (seq: " << std::to_string(validatorKeys_.sequence) << ")";
        }
    }
}

std::optional<RCLCxLedger>
RCLConsensus::Adaptor::acquireLedger(LedgerHash const& hash)
{
    // we need to switch the ledger we're working from
    auto const built = ledgerMaster_.getLedgerByHash(hash);
    if (!built)
    {
        if (acquiringLedger_ != hash)
        {
            // need to start acquiring the correct consensus LCL
            JLOG(j_.warn()) << "Need consensus ledger " << hash;

            // Tell the ledger acquire system that we need the consensus ledger
            acquiringLedger_ = hash;

            app_.getJobQueue().addJob(JtAdvance, "GetConsL1", [id = hash, &app = app_, this] {
                JLOG(j_.debug()) << "JOB advanceLedger getConsensusLedger1 started";
                app.getInboundLedgers().acquireAsync(id, 0, InboundLedger::Reason::CONSENSUS);
            });
        }
        return std::nullopt;
    }

    XRPL_ASSERT(
        !built->open() && built->isImmutable(),
        "xrpl::RCLConsensus::Adaptor::acquireLedger : valid ledger state");
    XRPL_ASSERT(
        built->header().hash == hash,
        "xrpl::RCLConsensus::Adaptor::acquireLedger : ledger hash match");

    // Notify inbound transactions of the new ledger sequence number
    inboundTransactions_.newRound(built->header().seq);

    return RCLCxLedger(built);
}

void
RCLConsensus::Adaptor::share(RCLCxPeerPos const& peerPos)
{
    protocol::TMProposeSet prop;

    auto const& proposal = peerPos.proposal();

    prop.set_proposeseq(proposal.proposeSeq());
    prop.set_closetime(proposal.closeTime().time_since_epoch().count());

    prop.set_currenttxhash(proposal.position().begin(), proposal.position().size());
    prop.set_previousledger(proposal.prevLedger().begin(), proposal.prevLedger().size());

    auto const pk = peerPos.publicKey().slice();
    prop.set_nodepubkey(pk.data(), pk.size());

    auto const sig = peerPos.signature();
    prop.set_signature(sig.data(), sig.size());

    app_.getOverlay().relay(prop, peerPos.suppressionID(), peerPos.publicKey());
}

void
RCLConsensus::Adaptor::share(RCLCxTx const& tx)
{
    // If we didn't relay this transaction recently, relay it to all peers
    if (app_.getHashRouter().shouldRelay(tx.id()))
    {
        JLOG(j_.debug()) << "Relaying disputed tx " << tx.id();
        auto const slice = tx.tx->slice();
        protocol::TMTransaction msg;
        msg.set_rawtransaction(slice.data(), slice.size());
        msg.set_status(protocol::tsNEW);
        msg.set_receivetimestamp(app_.getTimeKeeper().now().time_since_epoch().count());
        if (auto const seen = app_.getOpenLedger().current()->txSeen(tx.id()))
            msg.set_firstseen(txSeenMs(*seen));
        static std::set<Peer::ID> const kSkip{};
        app_.getOverlay().relay(tx.id(), msg, kSkip);
    }
    else
    {
        JLOG(j_.debug()) << "Not relaying disputed tx " << tx.id();
    }
}
void
RCLConsensus::Adaptor::propose(RCLCxPeerPos::Proposal const& proposal)
{
    JLOG(j_.trace()) << (proposal.isBowOut() ? "We bow out: " : "We propose: ")
                     << xrpl::to_string(proposal.prevLedger()) << " -> "
                     << xrpl::to_string(proposal.position());

    protocol::TMProposeSet prop;

    prop.set_currenttxhash(proposal.position().begin(), proposal.position().size());
    prop.set_previousledger(proposal.prevLedger().begin(), proposal.prevLedger().size());
    prop.set_proposeseq(proposal.proposeSeq());
    prop.set_closetime(proposal.closeTime().time_since_epoch().count());

    if (!validatorKeys_.keys)
    {
        JLOG(j_.warn()) << "RCLConsensus::Adaptor::propose: ValidatorKeys "
                           "not set: \n";
        return;
    }

    auto const& keys = *validatorKeys_.keys;

    prop.set_nodepubkey(keys.publicKey.data(), keys.publicKey.size());

    auto sig = signDigest(keys.publicKey, keys.secretKey, proposal.signingHash());

    prop.set_signature(sig.data(), sig.size());

    auto const suppression = proposalUniqueId(
        proposal.position(),
        proposal.prevLedger(),
        proposal.proposeSeq(),
        proposal.closeTime(),
        keys.publicKey,
        sig);

    app_.getHashRouter().addSuppression(suppression);

    app_.getOverlay().broadcast(prop);
}

void
RCLConsensus::Adaptor::share(RCLTxSet const& txns)
{
    inboundTransactions_.giveSet(txns.id(), txns.map, false);
}

std::optional<RCLTxSet>
RCLConsensus::Adaptor::acquireTxSet(RCLTxSet::ID const& setId)
{
    if (auto txns = inboundTransactions_.getSet(setId, true))
    {
        return RCLTxSet{std::move(txns)};
    }
    return std::nullopt;
}

bool
RCLConsensus::Adaptor::hasOpenTransactions() const
{
    return !app_.getOpenLedger().empty();
}

std::size_t
RCLConsensus::Adaptor::proposersValidated(LedgerHash const& h) const
{
    return app_.getValidations().numTrustedForLedger(h);
}

std::size_t
RCLConsensus::Adaptor::proposersFinished(RCLCxLedger const& ledger, LedgerHash const& h) const
{
    RCLValidations& vals = app_.getValidations();
    return vals.getNodesAfter(RCLValidatedLedger(ledger.ledger, vals.adaptor().journal()), h);
}

UInt256
RCLConsensus::Adaptor::getPrevLedger(
    UInt256 ledgerID,
    RCLCxLedger const& ledger,
    ConsensusMode mode)
{
    RCLValidations& vals = app_.getValidations();
    UInt256 netLgr = vals.getPreferred(
        RCLValidatedLedger{ledger.ledger, vals.adaptor().journal()},
        ledgerMaster_.getValidLedgerIndex());

    if (netLgr != ledgerID)
    {
        if (mode != ConsensusMode::WrongLedger)
            app_.getOPs().consensusViewChange();

        JLOG(j_.debug()) << json::Compact(app_.getValidations().getJsonTrie());
    }

    return netLgr;
}

std::chrono::milliseconds
initialPositionMinAge(ConsensusParms const& parms, bool standalone)
{
    return parms.fastRounds && !standalone ? parms.txMinAgeAtClose : std::chrono::milliseconds{0};
}

std::size_t
addInitialPositionTxs(
    OpenView const& view,
    SHAMap& set,
    TxSeenTime closeTime,
    std::chrono::milliseconds minAge)
{
    std::size_t young = 0;
    view.visitTxs([&](uint256 const& key, Slice txn, TxSeenTime seen) {
        if (closeTime - seen < minAge)
        {
            ++young;
            return;
        }
        set.addItem(SHAMapNodeType::TnTransactionNm, makeShamapitem(key, txn));
    });
    return young;
}

std::size_t
addBatchPositionTxs(
    OpenView const* view,
    TxBatchStore const& store,
    SHAMap& set,
    LedgerIndex closingSeq)
{
    std::size_t added = 0;
    store.forEachPositionTx(closingSeq, [&](std::shared_ptr<STTx const> const& tx) {
        auto const& id = tx->getTransactionID();
        if (view && !view->txExists(id))
            return;
        Serializer s;
        tx->add(s);
        set.addItem(SHAMapNodeType::TnTransactionNm, makeShamapitem(id, s.slice()));
        ++added;
    });
    return added;
}

bool
isBatchPositionTx(
    OpenView const* view,
    TxBatchStore const& store,
    uint256 const& txId,
    LedgerIndex closingSeq)
{
    return store.positionTx(txId, closingSeq) && ((view == nullptr) || view->txExists(txId));
}

bool
RCLConsensus::Adaptor::positionFromBatches() const
{
    auto const& batches = app_.getOverlay().txBatches();
    return batches.enabled() && !app_.config().standalone() && batches.active();
}

bool
RCLConsensus::Adaptor::mustInclude(RCLCxLedger const& prevLedger, RCLCxTx const& tx) const
{
    if (!positionFromBatches())
        return false;
    auto& batches = app_.getOverlay().txBatches();
    auto const open = batches.validatorPath() ? nullptr : app_.getOpenLedger().current();
    return isBatchPositionTx(open.get(), batches.store(), tx.id(), prevLedger.seq() + 1);
}

bool
RCLConsensus::Adaptor::positionPending(RCLCxLedger const& prevLedger) const
{
    return positionFromBatches() &&
        app_.getOverlay().txBatches().store().unheld(prevLedger.seq() + 1) != 0;
}

std::size_t
addConsensusTxs(
    SHAMap const& set,
    ParsedTxs& parsed,
    CanonicalTXSet& txs,
    std::set<TxID>& failed,
    beast::Journal j)
{
    std::size_t count = 0;
    for (auto const& item : set)
    {
        ++count;
        if (auto const it = parsed.find(item.key()); it != parsed.end())
        {
            txs.insert(it->second);
            continue;
        }
        try
        {
            auto tx = std::make_shared<STTx const>(SerialIter{item.slice()});
            txs.insert(tx);
            parsed.emplace(item.key(), std::move(tx));
            JLOG(j.debug()) << "    Tx: " << item.key();
        }
        catch (std::exception const& ex)
        {
            failed.insert(item.key());
            JLOG(j.warn()) << "    Tx: " << item.key() << " throws: " << ex.what();
        }
    }
    return count;
}

auto
RCLConsensus::Adaptor::onClose(
    RCLCxLedger const& ledger,
    NetClock::time_point const& closeTime,
    ConsensusMode mode) -> Result
{
    bool const wrongLCL = mode == ConsensusMode::WrongLedger;
    bool const proposing = mode == ConsensusMode::Proposing;

    auto const closeWall = std::chrono::system_clock::now();
    auto const closeSteady = std::chrono::steady_clock::now();
    auto const openMs = lastClose_
        ? std::chrono::duration_cast<std::chrono::milliseconds>(closeSteady - *lastClose_).count()
        : 0;
    lastClose_ = closeSteady;

    notify(protocol::neCLOSING_LEDGER, ledger, !wrongLCL);

    auto const& prevLedger = ledger.ledger;

    // Tell the ledger master not to acquire the ledger we're probably building
    ledgerMaster_.setBuildingLedger(prevLedger->header().seq + 1);

    auto const initialLedger = app_.getOpenLedger().current();

    auto initialSet = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, app_.getNodeFamily());
    initialSet->setUnbacked();

    // Propose what the other validators hold: with transaction batches, the certified batches
    // sealed before this ledger opened; otherwise the open transactions first seen long enough
    // ago. Standalone has no other validators, so it takes every open transaction.
    auto& batches = app_.getOverlay().txBatches();
    bool const fromBatches = positionFromBatches();
    std::size_t positionBatched = 0;
    std::size_t positionFallback = 0;
    std::size_t youngDeferred = 0;
    if (fromBatches)
    {
        // A validator proposes them all; another node only those its open ledger holds.
        positionBatched = addBatchPositionTxs(
            batches.validatorPath() ? nullptr : initialLedger.get(),
            batches.store(),
            *initialSet,
            prevLedger->header().seq + 1);
    }
    else
    {
        auto const minAge = initialPositionMinAge(parms_, app_.config().standalone());
        youngDeferred = addInitialPositionTxs(*initialLedger, *initialSet, closeWall, minAge);
        positionFallback = initialLedger->txCount() - youngDeferred;
    }

    // Add pseudo-transactions to the set
    if (app_.config().standalone() || (proposing && !wrongLCL))
    {
        if (prevLedger->isFlagLedger())
        {
            // previous ledger was flag ledger, add fee and amendment
            // pseudo-transactions
            auto const validations =
                app_.getValidators().negativeUNLFilter(app_.getValidations().getTrustedForLedger(
                    prevLedger->header().parentHash, prevLedger->seq() - 1));
            if (validations.size() >= app_.getValidators().quorum())
            {
                feeVote_->doVoting(prevLedger, validations, initialSet);
                app_.getAmendmentTable().doVoting(prevLedger, validations, initialSet, j_);
            }
        }
        else if (prevLedger->isVotingLedger())
        {
            // previous ledger was a voting ledger,
            // so the current consensus session is for a flag ledger,
            // add negative UNL pseudo-transactions
            nUnlVote_.doVoting(
                prevLedger,
                app_.getValidators().getTrustedMasterKeys(),
                app_.getValidations(),
                initialSet);
        }
    }

    // Now we need an immutable snapshot
    initialSet = initialSet->snapShot(false);

    // Counting the position's transactions walks the set, so only when Perf logs it.
    if (perfJ_.active(beast::Severity::Info))
    {
        std::size_t initialTxs = 0;
        initialSet->visitLeaves([&initialTxs](auto const&) { ++initialTxs; });
        // The close time resolution Consensus uses for this round.
        auto const closeResolution = getNextLedgerTimeResolution(
            ledger.closeTimeResolution(), ledger.closeAgree(), ledger.seq() + 1);
        // Certified batches peers may propose that this node does not hold yet.
        auto const unheld = batches.enabled() ? batches.store().unheld(ledger.seq() + 1) : 0;
        // The batches the position took and those max_position_txs left for later ledgers.
        auto const posBatches = fromBatches ? batches.store().positionBatches(ledger.seq() + 1)
                                            : TxBatchStore::PositionBatches{};
        JLOG(perfJ_.info()) << "close seq=" << ledger.seq() + 1 << " close_ms="
                            << std::chrono::duration_cast<std::chrono::milliseconds>(
                                   closeWall.time_since_epoch())
                                   .count()
                            << " open_ms=" << openMs << " txs=" << initialTxs
                            << " close_resolution_s=" << closeResolution.count()
                            << " young_deferred=" << youngDeferred
                            << " pos_batch=" << positionBatched
                            << " pos_fallback=" << positionFallback << " unheld_eligible=" << unheld
                            << " pos_batches=" << posBatches.selected
                            << " pos_skipped=" << posBatches.skipped;
    }

    // The peer transaction receive totals since the previous close; taking them resets them.
    auto const peerTx = app_.getOverlay().peerTxStats().take();
    JLOG(perfJ_.info()) << "peertx seq=" << ledger.seq() + 1 << ' ' << peerTx;
    if (auto& batches = app_.getOverlay().txBatches(); batches.enabled())
    {
        JLOG(perfJ_.info()) << "txbatches seq=" << ledger.seq() + 1 << ' ' << batches.takeStats();
    }

    if (!wrongLCL)
    {
        LedgerIndex const seq = prevLedger->header().seq + 1;
        CensorshipDetector<TxID, LedgerIndex>::TxIDSeqVec proposed;

        initialSet->visitLeaves(
            [&proposed, seq](boost::intrusive_ptr<SHAMapItem const> const& item) {
                proposed.emplace_back(item->key(), seq);
            });

        censorshipDetector_.propose(std::move(proposed));
    }

    // Needed because of the move below.
    auto const setHash = initialSet->getHash().asUInt256();

    return Result{
        std::move(initialSet),
        RCLCxPeerPos::Proposal{
            initialLedger->header().parentHash,
            RCLCxPeerPos::Proposal::kSeqJoin,
            setHash,
            closeTime,
            app_.getTimeKeeper().closeTime(),
            validatorKeys_.nodeID}};
}

void
RCLConsensus::Adaptor::onForceAccept(
    Result const& result,
    RCLCxLedger const& prevLedger,
    NetClock::duration const& closeResolution,
    ConsensusCloseTimes const& rawCloseTimes,
    ConsensusMode const& mode,
    json::Value&& consensusJson)
{
    doAccept(result, prevLedger, closeResolution, rawCloseTimes, mode, std::move(consensusJson));
}

void
RCLConsensus::Adaptor::onAccept(
    Result const& result,
    RCLCxLedger const& prevLedger,
    NetClock::duration const& closeResolution,
    ConsensusCloseTimes const& rawCloseTimes,
    ConsensusMode const& mode,
    json::Value&& consensusJson,
    bool const validating)
{
    JLOG(perfJ_.info()) << consensusPerfLine(prevLedger.seq() + 1, result.stats);
    if (auto& batches = app_.getOverlay().txBatches(); batches.enabled())
        batches.consensusReached(prevLedger.seq() + 1);
    app_.getJobQueue().addJob(
        JtAccept,
        "AcceptLedger",
        // NOLINTNEXTLINE(cppcoreguidelines-misleading-capture-default-by-value)
        [=, this, cj = std::move(consensusJson)] mutable {
            // Note that no lock is held or acquired during this job.
            // This is because generic Consensus guarantees that once a ledger
            // is accepted, the consensus results and capture by reference state
            // will not change until startRound is called (which happens via
            // endConsensus).
            RclConsensusLogger clog("onAccept", validating, j_);
            this->doAccept(result, prevLedger, closeResolution, rawCloseTimes, mode, std::move(cj));
            this->app_.getOPs().endConsensus(clog.ss());
        });
}

void
RCLConsensus::Adaptor::doAccept(
    Result const& result,
    RCLCxLedger const& prevLedger,
    NetClock::duration closeResolution,
    ConsensusCloseTimes const& rawCloseTimes,
    ConsensusMode const& mode,
    json::Value&& consensusJson)
{
    using SteadyClock = std::chrono::steady_clock;
    auto const start = SteadyClock::now();
    auto const cpuStart = perf::threadCpuNow();
    prevProposers_ = result.proposers;
    prevRoundTime_ = result.roundTime.read();

    bool closeTimeCorrect = false;

    bool const proposing = mode == ConsensusMode::Proposing;
    bool const haveCorrectLCL = mode != ConsensusMode::WrongLedger;
    bool const consensusFail = result.state == ConsensusState::MovedOn;

    auto consensusCloseTime = result.position.closeTime();

    if (consensusCloseTime == NetClock::time_point{})
    {
        // We agreed to disagree on the close time
        using namespace std::chrono_literals;
        consensusCloseTime = prevLedger.closeTime() + 1s;
        closeTimeCorrect = false;
    }
    else
    {
        // We agreed on a close time
        consensusCloseTime =
            effCloseTime(consensusCloseTime, closeResolution, prevLedger.closeTime());
        closeTimeCorrect = true;
    }

    JLOG(j_.debug()) << "Report: Prop=" << (proposing ? "yes" : "no")
                     << " val=" << (validating_ ? "yes" : "no")
                     << " corLCL=" << (haveCorrectLCL ? "yes" : "no")
                     << " fail=" << (consensusFail ? "yes" : "no");
    JLOG(j_.debug()) << "Report: Prev = " << prevLedger.id() << ":" << prevLedger.seq();

    //--------------------------------------------------------------------------
    std::set<TxID> failed;

    // We want to put transactions in an unpredictable but deterministic order:
    // we use the hash of the set.
    //
    // FIXME: Use a std::vector and a custom sorter instead of CanonicalTXSet?
    CanonicalTXSet retriableTxs{result.txns.map->getHash().asUInt256()};

    JLOG(j_.debug()) << "Building canonical tx set: " << retriableTxs.key();

    auto stepStart = SteadyClock::now();
    // Transactions batches hold are already parsed; the rest are parsed from the set.
    ParsedTxs parsed;
    if (auto& batches = app_.getOverlay().txBatches(); batches.enabled())
    {
        std::vector<uint256> ids;
        result.txns.map->visitLeaves([&ids](boost::intrusive_ptr<SHAMapItem const> const& item) {
            ids.push_back(item->key());
        });
        batches.store().findTxs(ids, parsed);
    }
    auto const txCount = addConsensusTxs(*result.txns.map, parsed, retriableTxs, failed, j_);
    auto const canonicalUs = perf::elapsedUs(stepStart);

    stepStart = SteadyClock::now();
    BuildLedgerTimes buildTimes;
    std::int64_t txqUs = 0;
    auto const builtLedger = buildLCL(
        prevLedger,
        retriableTxs,
        parsed,
        consensusCloseTime,
        closeTimeCorrect,
        closeResolution,
        result.roundTime.read(),
        failed,
        buildTimes,
        txqUs);
    auto const buildUs = perf::elapsedUs(stepStart);

    // buildLCL logged why the build failed. Clear the building marker here,
    // as consensusBuilt would have. LedgerMaster::checkAccept reads it.
    if (!builtLedger)
    {
        ledgerMaster_.setBuildingLedger(0);
        return;
    }

    auto const& built = *builtLedger;

    // Batched transactions this ledger applied or failed for good leave later positions.
    if (auto& batches = app_.getOverlay().txBatches(); batches.enabled())
    {
        HashSet<uint256> retry;
        for (auto const& r : retriableTxs)
            retry.insert(r.first.getTXID());
        std::vector<uint256> resolved;
        result.txns.map->visitLeaves([&](boost::intrusive_ptr<SHAMapItem const> const& item) {
            if (!retry.contains(item->key()))
                resolved.push_back(item->key());
        });
        batches.store().resolve(built.seq(), resolved, TxBatchStore::Clock::now());
    }

    auto const newLCLHash = built.id();
    JLOG(j_.debug()) << "Built ledger #" << built.seq() << ": " << newLCLHash;

    // Tell directly connected peers that we have a new LCL
    stepStart = SteadyClock::now();
    notify(protocol::neACCEPTED_LEDGER, built, haveCorrectLCL);
    auto const notifyUs = perf::elapsedUs(stepStart);

    stepStart = SteadyClock::now();

    // As long as we're in sync with the network, attempt to detect attempts
    // at censorship of transaction by tracking which ones don't make it in
    // after a period of time.
    if (haveCorrectLCL && result.state == ConsensusState::Yes)
    {
        std::vector<TxID> accepted;

        result.txns.map->visitLeaves(
            [&accepted](boost::intrusive_ptr<SHAMapItem const> const& item) {
                accepted.push_back(item->key());
            });

        // Track all the transactions which failed or were marked as retriable
        for (auto const& r : retriableTxs)
            failed.insert(r.first.getTXID());

        censorshipDetector_.check(
            std::move(accepted),
            [curr = built.seq(), j = app_.getJournal("CensorshipDetector"), &failed](
                UInt256 const& id, LedgerIndex seq) {
                if (failed.contains(id))
                    return true;

                auto const wait = curr - seq;

                if (wait && (wait % kCensorshipWarnInternal == 0))
                {
                    std::ostringstream ss;
                    ss << "Potential Censorship: Eligible tx " << id
                       << ", which we are tracking since ledger " << seq
                       << " has not been included as of ledger " << curr << ".";

                    JLOG(j.warn()) << ss.str();
                }

                return false;
            });
    }
    auto const censorshipUs = perf::elapsedUs(stepStart);

    stepStart = SteadyClock::now();
    if (validating_)
        validating_ = ledgerMaster_.isCompatible(*built.ledger, j_.warn(), "Not validating");

    if (validating_ && !consensusFail && app_.getValidations().canValidateSeq(built.seq()))
    {
        validate(built, result.txns, proposing);
        JLOG(j_.info()) << "CNF Val " << newLCLHash;
    }
    else
    {
        JLOG(j_.info()) << "CNF buildLCL " << newLCLHash;
    }
    auto const validateUs = perf::elapsedUs(stepStart);

    // See if we can accept a ledger as fully-validated
    stepStart = SteadyClock::now();
    ledgerMaster_.consensusBuilt(built.ledger, result.txns.id(), std::move(consensusJson));
    auto const consensusBuiltUs = perf::elapsedUs(stepStart);

    std::int64_t disputesUs = 0;
    std::int64_t lockUs = 0;
    std::int64_t openLedgerUs = 0;
    std::int64_t feeChangeUs = 0;

    //-------------------------------------------------------------------------
    {
        // Apply disputed transactions that didn't get in
        //
        // The first crack of transactions to get into the new
        // open ledger goes to transactions proposed by a validator
        // we trust but not included in the consensus set.
        //
        // These are done first because they are the most likely
        // to receive agreement during consensus. They are also
        // ordered logically "sooner" than transactions not mentioned
        // in the previous consensus round.
        //
        stepStart = SteadyClock::now();
        bool anyDisputes = false;
        for (auto const& [_, dispute] : result.disputes)
        {
            (void)_;
            if (!dispute.getOurVote())
            {
                // we voted NO
                try
                {
                    JLOG(j_.debug()) << "Test applying disputed transaction that did"
                                     << " not get in " << dispute.tx().id();

                    SerialIter sit(dispute.tx().tx->slice());
                    auto const txn = std::make_shared<STTx const>(sit);

                    // Disputed pseudo-transactions that were not accepted
                    // can't be successfully applied in the next ledger
                    if (isPseudoTx(*txn))
                        continue;

                    retriableTxs.insert(txn);

                    anyDisputes = true;
                }
                catch (std::exception const& ex)
                {
                    JLOG(j_.debug()) << "Failed to apply transaction we voted "
                                        "NO on. Exception: "
                                     << ex.what();
                }
            }
        }

        disputesUs = perf::elapsedUs(stepStart);

        // A validator's batched retries stay in the batch store for later positions.
        if (auto& batches = app_.getOverlay().txBatches(); batches.validatorPath())
        {
            for (auto it = retriableTxs.begin(); it != retriableTxs.end();)
            {
                if (batches.store().pending(it->first.getTXID()))
                {
                    it = retriableTxs.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        auto const lastVal = ledgerMaster_.getValidatedLedger();
        std::optional<Rules> rules;
        if (lastVal)
        {
            rules = makeRulesGivenLedger(*lastVal, app_.config().features);
        }
        else
        {
            rules.emplace(app_.config().features);
        }
        // Build the new open view before the locks, so submits do not wait behind it.
        auto prepared = app_.getOpenLedger().prepare(
            app_, *rules, built.ledger, anyDisputes, retriableTxs, TapNone);

        // Build new open ledger
        std::unique_lock lock{app_.getMasterMutex(), std::defer_lock};
        std::unique_lock sl{ledgerMaster_.peekMutex(), std::defer_lock};
        stepStart = SteadyClock::now();
        std::lock(lock, sl);
        lockUs = perf::elapsedUs(stepStart);

        stepStart = SteadyClock::now();
        app_.getOpenLedger().accept(
            app_,
            prepared,
            localTxs_.getTxSet(),
            TapNone,
            "consensus",
            [&](OpenView& view, beast::Journal j) {
                // Stuff the ledger with transactions from the queue.
                return app_.getTxQ().accept(app_, view);
            });
        openLedgerUs = perf::elapsedUs(stepStart);

        // Signal a potential fee change to subscribers after the open ledger
        // is created
        stepStart = SteadyClock::now();
        app_.getOPs().reportFeeChange();
        feeChangeUs = perf::elapsedUs(stepStart);
    }

    //-------------------------------------------------------------------------
    std::int64_t switchLclUs = 0;
    {
        stepStart = SteadyClock::now();
        ledgerMaster_.switchLCL(built.ledger);
        switchLclUs = perf::elapsedUs(stepStart);

        // Do these need to exist?
        XRPL_ASSERT(
            ledgerMaster_.getClosedLedger()->header().hash == built.id(),
            "xrpl::RCLConsensus::Adaptor::doAccept : ledger hash match");
        XRPL_ASSERT(
            app_.getOpenLedger().current()->header().parentHash == built.id(),
            "xrpl::RCLConsensus::Adaptor::doAccept : parent hash match");
    }

    // Retry held transactions against the new open ledger on the batch job.
    ledgerMaster_.applyHeldTransactions();

    //-------------------------------------------------------------------------
    // we entered the round with the network,
    // see how close our close time is to other node's
    //  close time reports, and update our clock.
    if ((mode == ConsensusMode::Proposing || mode == ConsensusMode::Observing) && !consensusFail)
    {
        JLOG(j_.info()) << "We closed at " << rawCloseTimes.self.time_since_epoch().count();
        int closeCount = 1;
        for (auto const& [t, v] : rawCloseTimes.peers)
        {
            JLOG(j_.info()) << std::to_string(v) << " time votes for "
                            << std::to_string(t.time_since_epoch().count());
            closeCount += v;
        }

        // Median handles outliers better than mean.
        auto const offset = medianCloseOffset(rawCloseTimes);
        JLOG(j_.info()) << "Our close offset is estimated at " << offset.count() << " ("
                        << closeCount << ")";

        app_.getTimeKeeper().adjustCloseTime(offset);
    }

    JLOG(perfJ_.info()) << "accept seq=" << built.seq() << " txs=" << txCount
                        << " canonical_us=" << canonicalUs << " build_us=" << buildUs
                        << " accum_apply_us=" << buildTimes.accumApplyUs
                        << " accumfree_us=" << buildTimes.accumFreeUs
                        << " skiplist_us=" << buildTimes.skipListUs
                        << " flush_us=" << buildTimes.flushUs
                        << " deferwait_us=" << buildTimes.deferWaitUs
                        << " deferwaits=" << app_.getNodeStore().deferredWaits()
                        << " unshare_us=" << buildTimes.unshareUs
                        << " accepted_us=" << buildTimes.acceptedUs
                        << " storeledger_us=" << buildTimes.storeLedgerUs << " txq_us=" << txqUs
                        << " notify_us=" << notifyUs << " censorship_us=" << censorshipUs
                        << " validate_us=" << validateUs
                        << " consensusbuilt_us=" << consensusBuiltUs
                        << " disputes_us=" << disputesUs
                        << " round_ms=" << result.roundTime.read().count() << " lock_us=" << lockUs
                        << " openledger_us=" << openLedgerUs << " feechange_us=" << feeChangeUs
                        << " switchlcl_us=" << switchLclUs << " total_us=" << perf::elapsedUs(start)
                        << " cpu_us=" << perf::elapsedCpuUs(cpuStart);
}

void
RCLConsensus::Adaptor::notify(
    protocol::NodeEvent ne,
    RCLCxLedger const& ledger,
    bool haveCorrectLCL)
{
    protocol::TMStatusChange s;

    if (!haveCorrectLCL)
    {
        s.set_newevent(protocol::neLOST_SYNC);
    }
    else
    {
        s.set_newevent(ne);
    }

    s.set_ledgerseq(ledger.seq());
    s.set_networktime(app_.getTimeKeeper().now().time_since_epoch().count());
    s.set_ledgerhashprevious(
        ledger.parentID().begin(), std::decay_t<decltype(ledger.parentID())>::kBytes);
    s.set_ledgerhash(ledger.id().begin(), std::decay_t<decltype(ledger.id())>::kBytes);

    std::uint32_t uMin = 0, uMax = 0;
    if (!ledgerMaster_.getFullValidatedRange(uMin, uMax))
    {
        uMin = 0;
        uMax = 0;
    }
    else
    {
        // Don't advertise ledgers we're not willing to serve
        uMin = std::max(uMin, ledgerMaster_.getEarliestFetch());
    }
    s.set_firstseq(uMin);
    s.set_lastseq(uMax);
    app_.getOverlay().foreach(SendAlways(std::make_shared<Message>(s, protocol::mtSTATUS_CHANGE)));
    JLOG(j_.trace()) << "send status change to peer";
}

std::optional<RCLCxLedger>
RCLConsensus::Adaptor::buildLCL(
    RCLCxLedger const& previousLedger,
    CanonicalTXSet& retriableTxs,
    ParsedTxs const& parsed,
    NetClock::time_point closeTime,
    bool closeTimeCorrect,
    NetClock::duration closeResolution,
    std::chrono::milliseconds roundTime,
    std::set<TxID>& failedTxs,
    BuildLedgerTimes& times,
    std::int64_t& txqUs)
{
    std::shared_ptr<Ledger> built;
    auto replayData = ledgerMaster_.releaseReplay();
    try
    {
        built = [&] {
            if (replayData)
            {
                XRPL_ASSERT(
                    replayData->parent()->header().hash == previousLedger.id(),
                    "xrpl::RCLConsensus::Adaptor::buildLCL : parent hash match");
                return buildLedger(*replayData, TapNone, app_, j_, &times);
            }
            return buildLedger(
                previousLedger.ledger,
                closeTime,
                closeTimeCorrect,
                closeResolution,
                app_,
                retriableTxs,
                failedTxs,
                j_,
                &times);
        }();
    }
    catch (std::exception const& ex)
    {
        // The ledger has not been stored, validated or switched to yet. Log the
        // failure and return no ledger. Put the replay data back so the next
        // attempt replays instead of silently building a normal ledger.
        if (replayData)
            ledgerMaster_.takeReplay(std::move(replayData));
        JLOG(j_.fatal()) << "Could not build the consensus ledger: " << ex.what();
        return std::nullopt;
    }

    // Update fee computations based on accepted txs
    using namespace std::chrono_literals;
    auto const txqStart = std::chrono::steady_clock::now();
    app_.getTxQ().processClosedLedger(app_, *built, roundTime > 5s, &parsed);
    txqUs = perf::elapsedUs(txqStart);

    // And stash the ledger in the ledger master
    auto const storeStart = std::chrono::steady_clock::now();
    bool const alreadyHad = ledgerMaster_.storeLedger(built);
    times.storeLedgerUs = perf::elapsedUs(storeStart);
    if (alreadyHad)
    {
        JLOG(j_.debug()) << "Consensus built ledger we already had";
    }
    else if (app_.getInboundLedgers().find(built->header().hash))
    {
        JLOG(j_.debug()) << "Consensus built ledger we were acquiring";
    }
    else
    {
        JLOG(j_.debug()) << "Consensus built new ledger";
    }
    return RCLCxLedger{std::move(built)};
}

void
RCLConsensus::Adaptor::validate(RCLCxLedger const& ledger, RCLTxSet const& txns, bool proposing)
{
    using namespace std::chrono_literals;

    auto validationTime = app_.getTimeKeeper().closeTime();
    if (validationTime <= lastValidationTime_)
        validationTime = lastValidationTime_ + 1s;
    lastValidationTime_ = validationTime;

    if (!validatorKeys_.keys)
    {
        JLOG(j_.warn()) << "RCLConsensus::Adaptor::validate: ValidatorKeys "
                           "not set\n";
        return;
    }

    auto const& keys = *validatorKeys_.keys;

    auto const v = std::make_shared<STValidation>(
        lastValidationTime_,
        keys.publicKey,
        keys.secretKey,
        validatorKeys_.nodeID,
        [&](STValidation& v) {
            v.setFieldH256(sfLedgerHash, ledger.id());
            v.setFieldH256(sfConsensusHash, txns.id());

            v.setFieldU32(sfLedgerSequence, ledger.seq());

            if (proposing)
                v.setFlag(kVfFullValidation);

            // Attest to the hash of what we consider to be the last fully
            // validated ledger. This may be the hash of the ledger we are
            // validating here, and that's fine.
            if (auto const vl = ledgerMaster_.getValidatedLedger())
                v.setFieldH256(sfValidatedHash, vl->header().hash);

            v.setFieldU64(sfCookie, valCookie_);

            // Report our server version every flag ledger:
            if (ledger.ledger->isVotingLedger())
                v.setFieldU64(sfServerVersion, build_info::getEncodedVersion());

            // Report our load
            {
                auto const& ft = app_.getFeeTrack();
                auto const fee = std::max(ft.getLocalFee(), ft.getClusterFee());
                if (fee > ft.getLoadBase())
                    v.setFieldU32(sfLoadFee, fee);
            }

            // If the next ledger is a flag ledger, suggest fee changes and
            // new features:
            if (ledger.ledger->isVotingLedger())
            {
                // Fees:
                feeVote_->doValidation(ledger.ledger->fees(), ledger.ledger->rules(), v);

                // Amendments
                // FIXME: pass `v` and have the function insert the array
                // directly?
                auto const amendments =
                    app_.getAmendmentTable().doValidation(getEnabledAmendments(*ledger.ledger));

                if (!amendments.empty())
                    v.setFieldV256(sfAmendments, STVector256(sfAmendments, amendments));
            }
        });

    auto const serialized = v->getSerialized();

    // suppress it if we receive it
    app_.getHashRouter().addSuppression(validationUniqueId(makeSlice(serialized)));

    handleNewValidation(app_, v, "local", j_);

    // Broadcast to all our peers:
    protocol::TMValidation val;
    val.set_validation(serialized.data(), serialized.size());
    app_.getOverlay().broadcast(val);

    // Publish to all our subscribers:
    app_.getOPs().pubValidation(v);
}

void
RCLConsensus::Adaptor::onModeChange(ConsensusMode before, ConsensusMode after)
{
    JLOG(j_.info()) << "Consensus mode change before=" << to_string(before)
                    << ", after=" << to_string(after);

    // If we were proposing but aren't any longer, we need to reset the
    // censorship tracking to avoid bogus warnings.
    if ((before == ConsensusMode::Proposing || before == ConsensusMode::Observing) &&
        before != after)
        censorshipDetector_.reset();

    mode_ = after;
}

json::Value
RCLConsensus::getJson(bool full) const
{
    json::Value ret;
    {
        std::scoped_lock const _{mutex_};
        ret = consensus_.getJson(full);
    }
    ret["validating"] = adaptor_.validating();
    return ret;
}

void
RCLConsensus::timerEntry(
    NetClock::time_point const& now,
    std::unique_ptr<std::stringstream> const& clog)
{
    try
    {
        std::scoped_lock const _{mutex_};
        consensus_.timerEntry(now, clog);
    }
    catch (SHAMapMissingNode const& mn)
    {
        // This should never happen
        std::stringstream ss;
        ss << "During consensus timerEntry: " << mn.what();
        JLOG(j_.error()) << ss.str();
        CLOG(clog) << ss.str();
        rethrow();
    }
}

void
RCLConsensus::gotTxSet(NetClock::time_point const& now, RCLTxSet const& txSet)
{
    try
    {
        std::scoped_lock const _{mutex_};
        consensus_.gotTxSet(now, txSet);
    }
    catch (SHAMapMissingNode const& mn)
    {
        // This should never happen
        JLOG(j_.error()) << "During consensus gotTxSet: " << mn.what();
        rethrow();
    }
}

/**
 * @see Consensus::simulate
 */

void
RCLConsensus::simulate(
    NetClock::time_point const& now,
    std::optional<std::chrono::milliseconds> consensusDelay)
{
    std::scoped_lock const _{mutex_};
    consensus_.simulate(now, consensusDelay);
}

bool
RCLConsensus::peerProposal(NetClock::time_point const& now, RCLCxPeerPos const& newProposal)
{
    std::scoped_lock const _{mutex_};
    return consensus_.peerProposal(now, newProposal);
}

bool
RCLConsensus::Adaptor::preStartRound(RCLCxLedger const& prevLgr, HashSet<NodeID> const& nowTrusted)
{
    // We have a key, we do not want out of sync validations after a restart
    // and are not amendment blocked.
    validating_ = validatorKeys_.keys && prevLgr.seq() >= app_.getMaxDisallowedLedger() &&
        !app_.getOPs().isBlocked();

    // If we are not running in standalone mode and there's a configured UNL,
    // check to make sure that it's not expired.
    if (validating_ && !app_.config().standalone() && (app_.getValidators().count() != 0u))
    {
        auto const when = app_.getValidators().expires();

        if (!when || *when < app_.getTimeKeeper().now())
        {
            JLOG(j_.error()) << "Voluntarily bowing out of consensus process "
                                "because of an expired validator list.";
            validating_ = false;
        }
    }

    // If this node's operator publishes a manifest revoking the validator master
    // key, or naming a different signing key for it, stop publishing validations.
    // They will not be valid. Peers that have processed the manifest will not
    // trust this node's validations until the node's configuration is updated to
    // use the new manifest.
    if (validating_ && validatorKeys_.keys)
    {
        auto const& keys = *validatorKeys_.keys;
        auto const& manifests = app_.getValidatorManifests();
        if (manifests.revoked(keys.masterPublicKey) ||
            manifests.getSigningKey(keys.masterPublicKey) != keys.publicKey)
        {
            JLOG(j_.error()) << "Voluntarily bowing out of consensus process "
                                "because this node's validator signing key is not the "
                                "current signing key for master key "
                             << toBase58(TokenType::NodePublic, keys.masterPublicKey)
                             << "; restart with a current [validator_token].";
            validating_ = false;
        }
    }

    bool const synced = app_.getOPs().getOperatingMode() == OperatingMode::FULL;

    if (validating_)
    {
        JLOG(j_.info()) << "Entering consensus process, validating, synced="
                        << (synced ? "yes" : "no");
    }
    else
    {
        // Otherwise we just want to monitor the validation process.
        JLOG(j_.info()) << "Entering consensus process, watching, synced="
                        << (synced ? "yes" : "no");
    }

    // Notify inbound ledgers that we are starting a new round
    inboundTransactions_.newRound(prevLgr.seq());

    // Notify NegativeUNLVote that new validators are added
    if (!nowTrusted.empty())
        nUnlVote_.newValidators(prevLgr.seq() + 1, nowTrusted);

    // propose only if we're in sync with the network (and validating)
    return validating_ && synced;
}

bool
RCLConsensus::Adaptor::haveValidated() const
{
    return ledgerMaster_.haveValidated();
}

LedgerIndex
RCLConsensus::Adaptor::getValidLedgerIndex() const
{
    return ledgerMaster_.getValidLedgerIndex();
}

std::pair<std::size_t, HashSet<RCLConsensus::Adaptor::NodeIDT>>
RCLConsensus::Adaptor::getQuorumKeys() const
{
    return app_.getValidators().getQuorumKeys();
}

std::size_t
RCLConsensus::Adaptor::getLaggards(
    LedgerT::Seq const seq,
    HashSet<RCLConsensus::Adaptor::NodeIDT>& trustedNodes) const
{
    return app_.getValidations().laggards(seq, trustedNodes);
}

bool
RCLConsensus::Adaptor::validator() const
{
    return validatorKeys_.keys.has_value();
}

void
RCLConsensus::Adaptor::updateOperatingMode(std::size_t const positions) const
{
    if ((positions == 0u) && app_.getOPs().isFull())
        app_.getOPs().setMode(OperatingMode::CONNECTED);
}

void
RCLConsensus::startRound(
    NetClock::time_point const& now,
    RCLCxLedger::ID const& prevLgrId,
    RCLCxLedger const& prevLgr,
    HashSet<NodeID> const& nowUntrusted,
    HashSet<NodeID> const& nowTrusted,
    std::unique_ptr<std::stringstream> const& clog)
{
    std::scoped_lock const _{mutex_};
    consensus_.startRound(
        now, prevLgrId, prevLgr, nowUntrusted, adaptor_.preStartRound(prevLgr, nowTrusted), clog);
}

RclConsensusLogger::RclConsensusLogger(char const* label, bool const validating, beast::Journal j)
    : j_(j)
{
    if (!validating && !j.info())
        return;
    start_ = std::chrono::steady_clock::now();
    ss_ = std::make_unique<std::stringstream>();
    header_ = "ConsensusLogger ";
    header_ += label;
    header_ += ": ";
}

RclConsensusLogger::~RclConsensusLogger()
{
    if (!ss_)
        return;
    auto const duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_);
    std::stringstream outSs;
    outSs << header_ << "duration " << (duration.count() / 1000) << '.' << std::setw(3)
          << std::setfill('0') << (duration.count() % 1000) << "s. " << ss_->str();
    j_.sink().writeAlways(beast::Severity::Info, outSs.str());
}

}  // namespace xrpl
