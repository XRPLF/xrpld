#include <xrpld/app/ledger/BuildLedger.h>

#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/BuildReadView.h>
#include <xrpl/ledger/CachedView.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/entries/FeeSettingsEntry.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/protocol/Indexes.h>  // IWYU pragma: keep
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SystemParameters.h>  // IWYU pragma: keep
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/tx/Schedule.h>
#include <xrpl/tx/apply.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace xrpl {

namespace {

// Destroys `held` on a JtReleaseViews job rather than on the calling thread; at once when the
// job queue takes no more jobs.
void
releaseOnJob(Application& app, std::shared_ptr<void const> held)
{
    if (!held)
        return;
    app.getJobQueue().addJob(
        JtReleaseViews, "releaseViews", [held = std::move(held)]() mutable { held.reset(); });
}

}  // namespace

/* Generic buildLedgerImpl that dispatches to ApplyTxs invocable with signature
    void(OpenView&, ReadView const& base), where base is the view accum reads
   It is responsible for adding transactions to the open view to generate the
   new ledger. It is generic since the mechanics differ for consensus
   generated ledgers versus replayed ledgers.
*/
template <class ApplyTxs>
std::shared_ptr<Ledger>
buildLedgerImpl(
    std::shared_ptr<Ledger const> const& parent,
    NetClock::time_point closeTime,
    bool const closeTimeCorrect,
    NetClock::duration closeResolution,
    Application& app,
    beast::Journal j,
    BuildLedgerTimes* times,
    bool deferNodeWrites,
    ApplyTxs&& applyTxs)
{
    auto built = std::make_shared<Ledger>(*parent, closeTime);
    // Writes and hashes a consensus build's root subtrees on the workers, enabled or not.
    auto const workers = deferNodeWrites ? app.config().parallelApplyWorkers : 1u;

    if (built->isFlagLedger())
    {
        built->updateNegativeUNL();
    }

    // Set up to write SHAMap changes to our database,
    //   perform updates, extract changes

    std::chrono::steady_clock::time_point stepStart;
    {
        // Parallel apply reads base from several threads, so it reads through the shared
        // CachedSLEs; a serial build reads through a BuildReadView. built is unchanged until
        // accum.apply.
        auto const base = [&]() -> std::shared_ptr<ReadView const> {
            if (app.config().parallelApplyEnabled)
                return std::make_shared<CachedLedger const>(built, app.getCachedSLEs());

            auto const maxEntries = app.config().ledgerBuildEntryCacheMaxEntries.value_or(
                BuildReadView::kDefaultMaxEntries);
            if (maxEntries == 0)
                return built;

            return std::make_shared<BuildReadView const>(*built, maxEntries);
        }();
        // Freed on a job once applied; it holds base until then.
        auto accum = std::make_shared<OpenView>(base.get(), base);
        XRPL_ASSERT(!accum->open(), "xrpl::buildLedgerImpl : valid ledger state");
        applyTxs(*accum, *base);
        stepStart = std::chrono::steady_clock::now();
        accum->apply(*built, workers);
        if (times)
            times->accumApplyUs = perf::elapsedUs(stepStart);
        stepStart = std::chrono::steady_clock::now();
        releaseOnJob(app, std::move(accum));
    }
    if (times)
        times->accumFreeUs = perf::elapsedUs(stepStart);

    stepStart = std::chrono::steady_clock::now();
    built->updateSkipList();
    if (times)
        times->skipListUs = perf::elapsedUs(stepStart);
    {
        // Write the final version of all modified SHAMap
        // nodes to the node store to preserve the new LCL
        auto const flushStart = std::chrono::steady_clock::now();
        int asf = 0;
        int tmf = 0;
        if (deferNodeWrites)
        {
            // Hashes as below; the nodes are fetchable at once and reach the
            // backend on the NodeStore's writer thread.
            node_store::Batch nodes;
            asf = built->stateMap().flushDirty(NodeObjectType::AccountNode, nodes, workers);
            tmf = built->txMap().flushDirty(NodeObjectType::TransactionNode, nodes, workers);
            auto const seq = built->header().seq;
            // Hold the build while the writer is more than max_deferred_objects behind.
            auto const waited = app.getNodeStore().waitDeferredBelowLimit();
            if (times)
                times->deferWaitUs = waited.count();
            app.getNodeStore().storeDeferred(
                std::move(nodes),
                seq,
                [perfJ = app.getJournal("Perf"), seq](
                    std::size_t objects, std::chrono::microseconds elapsed) {
                    JLOG(perfJ.info()) << "nodewrite seq=" << seq << " objects=" << objects
                                       << " us=" << elapsed.count();
                });
        }
        else
        {
            asf = built->stateMap().flushDirty(NodeObjectType::AccountNode);
            tmf = built->txMap().flushDirty(NodeObjectType::TransactionNode);
        }
        if (times)
            times->flushUs = perf::elapsedUs(flushStart);
        JLOG(j.debug()) << "Flushed " << asf << " accounts and " << tmf << " transaction nodes";
    }
    stepStart = std::chrono::steady_clock::now();
    built->unshare();
    if (times)
        times->unshareUs = perf::elapsedUs(stepStart);

    // Accept ledger
    XRPL_ASSERT(
        built->header().seq < kXrpLedgerEarliestFees || FeeSettingsEntryR(*built),
        "xrpl::buildLedgerImpl : valid ledger fees");
    // The invariant: a ledger this function returns has both maps immutable, which is what
    // setAccepted() reports on (see Ledger::setImmutable()). Nothing downstream re-checks it.
    //
    // logicError() rather than UNREACHABLE(): the consensus caller acts on this ledger straight
    // away, so the stop has to name this site in every build rather than only where assertions
    // are on. See RCLConsensus::Adaptor::buildLCL().
    stepStart = std::chrono::steady_clock::now();
    if (!built->setAccepted(closeTime, closeResolution, closeTimeCorrect))
    {
        // LCOV_EXCL_START
        logicError("buildLedgerImpl: accepted ledger map is invalid");
        // LCOV_EXCL_STOP
    }
    if (times)
        times->acceptedUs = perf::elapsedUs(stepStart);

    return built;
}

namespace {

/**
 * What a scheduled first pass did.
 */
struct ScheduledPass
{
    int applied = 0;
    /**
     * Independent groups applied; 1 when the merge fell back to serial.
     */
    std::size_t groups = 0;
    /**
     * Transactions in the largest group.
     */
    std::size_t largest = 0;
    /**
     * Waves the groups applied in, one after another; 1 when the merge fell back to serial.
     */
    std::size_t waves = 0;
};

/**
 * The first apply pass of applyTransactions, run through the access-set
 * scheduler.
 *
 * Independent groups apply concurrently over `built`; each transaction gets the
 * outcome the serial first pass would give it, and is erased from `txns`
 * (applied or failed) or left there (retry) exactly as that pass would.
 *
 * @return what the pass did, or std::nullopt when `view` already holds
 *         transactions; `txns` is then unchanged.
 */
std::optional<ScheduledPass>
applyFirstPassScheduled(
    Application& app,
    ReadView const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    BuildLedgerTimes* times)
{
    // The scheduled pass reads `built` directly, so `view` must hold nothing yet.
    if (view.txCount() != 0)
        return std::nullopt;

    std::vector<std::shared_ptr<STTx const>> ordered;
    ordered.reserve(txns.size());
    for (auto it = txns.begin(); it != txns.end();)
    {
        if (built.txExists(it->first.getTXID()))
        {
            it = txns.erase(it);
            continue;
        }
        ordered.push_back(it->second);
        ++it;
    }

    auto const workers = app.config().parallelApplyWorkers;
    auto const scheduleStart = std::chrono::steady_clock::now();
    auto const sched = scheduleApply(ordered, built, scheduleGroupCap(ordered.size(), workers));
    if (times != nullptr)
        times->scheduleUs = perf::elapsedUs(scheduleStart);

    auto res = applySchedule(app, built, view, sched, true, j, workers);
    auto const releaseStart = std::chrono::steady_clock::now();
    releaseOnJob(app, std::move(res.views));
    if (times != nullptr)
    {
        times->fillUs = res.fillUs;
        times->groupsUs = res.groupsUs;
        times->overlapUs = res.overlapUs;
        times->mergeUs = res.mergeUs;
        times->groupsFreeUs = perf::elapsedUs(releaseStart);
    }

    std::size_t pos = 0;
    for (auto it = txns.begin(); it != txns.end(); ++pos)
    {
        switch (res.outcomes[pos])
        {
            case ApplyTransactionResult::Success:
                it = txns.erase(it);
                break;

            case ApplyTransactionResult::Fail:
                failed.insert(it->first.getTXID());
                it = txns.erase(it);
                break;

            case ApplyTransactionResult::Retry:
                ++it;
        }
    }

    JLOG(j.debug()) << "Parallel apply: " << res.applied << " applied across " << res.groupCount
                    << " group(s) in " << sched.waves.size() << " wave(s)";

    std::size_t largest = ordered.size();
    if (!res.fullySerial)
    {
        largest = 0;
        for (auto const& g : sched.groups)
            largest = std::max(largest, g.txns.size());
    }
    return ScheduledPass{
        .applied = static_cast<int>(res.applied),
        .groups = res.groupCount,
        .largest = largest,
        .waves = res.fullySerial ? 1 : sched.waves.size()};
}

}  // namespace

/**
 * Apply a set of consensus transactions to a ledger.
 *
 * @param app Handle to application
 * @param built the ledger being built, as the view reads it
 * @param txns the set of transactions to apply,
 * @param failed set of transactions that failed to apply
 * @param view ledger to apply to
 * @param j Journal for logging
 * @param times When set, receives the time of the first pass
 * @return number of transactions applied; transactions to retry left in txns
 */
std::size_t
applyTransactions(
    Application& app,
    ReadView const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    BuildLedgerTimes* times)
{
    auto const start = std::chrono::steady_clock::now();
    auto const inputTxs = txns.size();
    std::optional<ScheduledPass> scheduled;
    std::int64_t pass0Us = 0;
    int passes = 0;

    bool certainRetry = true;
    std::size_t count = 0;

    // Attempt to apply all of the retriable transactions
    for (int pass = 0; pass < LEDGER_TOTAL_PASSES; ++pass)
    {
        auto const passStart = std::chrono::steady_clock::now();
        ++passes;
        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass << " begins ("
                        << txns.size() << " transactions)";
        int changes = 0;

        if (pass == 0 && app.config().parallelApplyEnabled)
            scheduled = applyFirstPassScheduled(app, built, txns, failed, view, j, times);
        bool const scheduledPass = pass == 0 && scheduled;
        if (scheduledPass)
            changes = scheduled->applied;

        // A scheduled first pass has already applied every transaction it could.
        auto it = scheduledPass ? txns.end() : txns.begin();

        while (it != txns.end())
        {
            auto const txid = it->first.getTXID();

            try
            {
                if (pass == 0 && built.txExists(txid))
                {
                    it = txns.erase(it);
                    continue;
                }

                switch (applyTransaction(app, view, *it->second, certainRetry, TapNone, j))
                {
                    case ApplyTransactionResult::Success:
                        it = txns.erase(it);
                        ++changes;
                        break;

                    case ApplyTransactionResult::Fail:
                        failed.insert(txid);
                        it = txns.erase(it);
                        break;

                    case ApplyTransactionResult::Retry:
                        ++it;
                }
            }
            catch (std::exception const& ex)
            {
                JLOG(j.warn()) << "Transaction " << txid << " throws: " << ex.what();
                failed.insert(txid);
                it = txns.erase(it);
            }
        }

        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass << " completed ("
                        << changes << " changes)";
        if (pass == 0)
        {
            pass0Us = perf::elapsedUs(passStart);
            if (times != nullptr)
                times->pass0Us = pass0Us;
        }

        // Accumulate changes.
        count += changes;

        // A non-retry pass made no changes
        if ((changes == 0) && !certainRetry)
            break;

        // Stop retriable passes
        if ((changes == 0) || (pass >= LEDGER_RETRY_PASSES))
            certainRetry = false;
    }

    // If there are any transactions left, we must have
    // tried them in at least one final pass
    XRPL_ASSERT(txns.empty() || !certainRetry, "xrpl::applyTransactions : retry transactions");

    auto const perfJ = app.getJournal("Perf");
    JLOG(perfJ.info()) << "build seq=" << built.header().seq << " txs=" << inputTxs
                       << " scheduled=" << (scheduled ? 1 : 0)
                       << " groups=" << (scheduled ? scheduled->groups : 0)
                       << " largest=" << (scheduled ? scheduled->largest : 0)
                       << " waves=" << (scheduled ? scheduled->waves : 0) << " workers="
                       << (app.config().parallelApplyEnabled ? app.config().parallelApplyWorkers
                                                             : 0)
                       << " pass0_us=" << pass0Us
                       << " schedule_us=" << (times != nullptr ? times->scheduleUs : 0)
                       << " fill_us=" << (times != nullptr ? times->fillUs : 0)
                       << " groups_us=" << (times != nullptr ? times->groupsUs : 0)
                       << " overlap_us=" << (times != nullptr ? times->overlapUs : 0)
                       << " merge_us=" << (times != nullptr ? times->mergeUs : 0)
                       << " groupsfree_us=" << (times != nullptr ? times->groupsFreeUs : 0)
                       << " passes=" << passes << " total_us=" << perf::elapsedUs(start);
    return count;
}

// Build a ledger from consensus transactions
std::shared_ptr<Ledger>
buildLedger(
    std::shared_ptr<Ledger const> const& parent,
    NetClock::time_point closeTime,
    bool const closeTimeCorrect,
    NetClock::duration closeResolution,
    Application& app,
    CanonicalTXSet& txns,
    std::set<TxID>& failedTxns,
    beast::Journal j,
    BuildLedgerTimes* times)
{
    JLOG(j.debug()) << "Report: Transaction Set = " << txns.key() << ", close "
                    << closeTime.time_since_epoch().count()
                    << (closeTimeCorrect ? "" : " (incorrect)");

    return buildLedgerImpl(
        parent,
        closeTime,
        closeTimeCorrect,
        closeResolution,
        app,
        j,
        times,
        true,
        [&](OpenView& accum, ReadView const& built) {
            JLOG(j.debug()) << "Attempting to apply " << txns.size() << " transactions";

            auto const applied = applyTransactions(app, built, txns, failedTxns, accum, j, times);

            if (!txns.empty() || !failedTxns.empty())
            {
                JLOG(j.debug()) << "Applied " << applied << " transactions; " << failedTxns.size()
                                << " failed and " << txns.size() << " will be retried. "
                                << "Total transactions in ledger (including Inner Batch): "
                                << accum.txCount();
            }
            else
            {
                JLOG(j.debug()) << "Applied " << applied << " transactions. "
                                << "Total transactions in ledger (including Inner Batch): "
                                << accum.txCount();
            }
        });
}

// Build a ledger by replaying
std::shared_ptr<Ledger>
buildLedger(
    LedgerReplay const& replayData,
    ApplyFlags applyFlags,
    Application& app,
    beast::Journal j,
    BuildLedgerTimes* times)
{
    auto const& replayLedger = replayData.replay();

    JLOG(j.debug()) << "Report: Replay Ledger " << replayLedger->header().hash;

    return buildLedgerImpl(
        replayData.parent(),
        replayLedger->header().closeTime,
        ((replayLedger->header().closeFlags & kSLcfNoConsensusTime) == 0),
        replayLedger->header().closeTimeResolution,
        app,
        j,
        times,
        false,
        [&](OpenView& accum, ReadView const&) {
            for (auto& tx : replayData.orderedTxns())
            {
                // Inner batch transactions are applied as part of their outer
                // Batch transaction, never on their own. Skip them here so they
                // are not re-applied a second time outside of the batch during
                // replay.
                if (tx.second->isFlag(tfInnerBatchTxn))
                    continue;
                applyTransaction(app, accum, *tx.second, false, applyFlags, j);
            }
        });
}

}  // namespace xrpl
