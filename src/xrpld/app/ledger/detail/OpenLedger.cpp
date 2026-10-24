#include <xrpld/app/ledger/OpenLedger.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/TxQ.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/core/HashRouter.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>  // IWYU pragma: keep
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/server/NetworkOPs.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/tx/apply.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xrpl {

OpenLedger::OpenLedger(
    std::shared_ptr<Ledger const> const& ledger,
    CachedSLEs& cache,
    beast::Journal journal,
    beast::Journal perfJournal)
    : j_(journal), perfJ_(perfJournal), cache_(cache), current_(create(ledger->rules(), ledger))
{
}

bool
OpenLedger::empty() const
{
    // Reads the published view, so it does not wait for a modify in progress.
    return current()->txCount() == 0;
}

std::shared_ptr<OpenView const>
OpenLedger::current() const
{
    std::scoped_lock const lock(currentMutex_);
    return current_;
}

bool
OpenLedger::modify(ModifyType const& f)
{
    auto const start = std::chrono::steady_clock::now();
    // Declared before the locks so the replaced view is freed after both are released.
    std::shared_ptr<OpenView const> previous;
    std::scoped_lock const lock1(modifyMutex_);
    auto const lockUs = perf::elapsedUs(start);
    auto const baseTxs = current_->txCount();
    auto const copyStart = std::chrono::steady_clock::now();
    auto next = std::make_shared<OpenView>(*current_);
    auto const copyUs = perf::elapsedUs(copyStart);
    auto const fStart = std::chrono::steady_clock::now();
    auto const changed = f(*next, j_);
    auto const fUs = perf::elapsedUs(fStart);
    if (changed)
    {
        std::scoped_lock const lock2(currentMutex_);
        previous = std::exchange(current_, std::move(next));
    }
    JLOG(perfJ_.info()) << "modify lock_us=" << lockUs << " copy_us=" << copyUs << " f_us=" << fUs
                        << " base_txs=" << baseTxs << " changed=" << (changed ? 1 : 0);
    return changed;
}

void
OpenLedger::accept(
    Application& app,
    Rules const& rules,
    std::shared_ptr<Ledger const> const& ledger,
    OrderedTxs const& locals,
    bool retriesFirst,
    OrderedTxs& retries,
    ApplyFlags flags,
    std::string_view suffix,
    ModifyType const& f)
{
    auto const start = std::chrono::steady_clock::now();
    JLOG(j_.trace()) << "accept ledger " << ledger->seq() << " " << suffix;
    // One accept at a time, so the open view only grows between the snapshot and the lock.
    std::scoped_lock const acceptLock(acceptMutex_);
    AcceptCounts counts;
    auto next = create(rules, ledger);
    if (retriesFirst)
    {
        // Handle disputed tx, outside lock
        applyRetries(app, *next, retries, flags, j_);
    }

    // Apply the tx of a snapshot of the open view outside the lock, so modify() is not blocked.
    auto const snapStart = std::chrono::steady_clock::now();
    auto snap = current();
    counts.snapTxs = snap->txCount();
    // First-seen times of open transactions left for the retry passes.
    std::map<uint256, TxSeenTime> retriedSeen;
    applyOpenTxs(app, *next, *ledger, *snap, nullptr, retries, retriedSeen, flags, j_, counts);
    auto const snapUs = perf::elapsedUs(snapStart);
    JLOG(j_.debug()) << "accept snapshot seq=" << ledger->seq() << " txs=" << counts.snapTxs;

    std::shared_ptr<OpenView const> replaced;
    std::size_t openTxs = 0;
    std::int64_t lockUs = 0;
    std::int64_t underLockUs = 0;
    {
        // Block calls to modify, otherwise
        // new tx going into the open ledger
        // would get lost.
        auto const lockStart = std::chrono::steady_clock::now();
        std::scoped_lock const lock1(modifyMutex_);
        lockUs = perf::elapsedUs(lockStart);
        auto const underLockStart = std::chrono::steady_clock::now();
        openTxs = current_->txCount();
        // Apply tx added to the open view since the snapshot; modify() only adds tx
        if (current_ != snap)
        {
            counts.deltaTxs = openTxs - counts.snapTxs;
            applyOpenTxs(
                app,
                *next,
                *ledger,
                *current_,
                snap.get(),
                retries,
                retriedSeen,
                flags,
                j_,
                counts);
        }
        if (!current_->txs.empty())
            applyRetries(app, *next, retries, flags, j_);
        for (auto const& [txId, seen] : retriedSeen)
            next->keepTxSeen(txId, seen);
        // Call the modifier
        if (f)
            f(*next, j_);
        // Apply local tx; one already in the closed ledger or the new open view would fail
        for (auto const& item : locals)
        {
            auto const txId = item.second->getTransactionID();
            if (ledger->txExists(txId) || next->txExists(txId))
            {
                ++counts.localsSkipped;
                continue;
            }
            ++counts.localsApplied;
            app.getTxQ().apply(app, *next, item.second, flags, j_);
        }

        // Switch to the new open view
        {
            std::scoped_lock const lock2(currentMutex_);
            replaced = std::exchange(current_, next);
        }
        underLockUs = perf::elapsedUs(underLockStart);
    }

    // The published view is immutable, so relay reads it outside the locks.
    auto const relayStart = std::chrono::steady_clock::now();
    relay(app, *next, counts);
    auto const relayUs = perf::elapsedUs(relayStart);

    // Free the replaced views outside the locks.
    replaced.reset();
    snap.reset();

    JLOG(perfJ_.info()) << "openaccept seq=" << ledger->seq() << " txs=" << openTxs
                        << " skipped=" << counts.skipped << " reapplied=" << counts.reapplied
                        << " deserialized=" << counts.deserialized
                        << " locals_applied=" << counts.localsApplied
                        << " locals_skipped=" << counts.localsSkipped
                        << " relayed=" << counts.relayed
                        << " relay_deserialized=" << counts.relayDeserialized
                        << " snap_txs=" << counts.snapTxs << " delta_txs=" << counts.deltaTxs
                        << " snap_us=" << snapUs << " lock_us=" << lockUs
                        << " under_lock_us=" << underLockUs << " relay_us=" << relayUs
                        << " total_us=" << perf::elapsedUs(start);
}

void
OpenLedger::relay(Application& app, OpenView const& view, AcceptCounts& counts) const
{
    std::vector<NetworkOPs::TxRelay> relays;
    // If we didn't relay this transaction recently, relay it to all peers
    view.visitTxs([&](uint256 const& txId, Slice txn, TxSeenTime seen) {
        auto toSkip = app.getHashRouter().shouldRelay(txId);
        if (!toSkip)
            return;

        ++counts.relayDeserialized;
        SerialIter sit(txn);
        auto tx = std::make_shared<STTx const>(sit);

        // skip batch txns
        // The flag should only be settable if Batch feature is enabled. If
        // Batch is not enabled, the flag is always invalid, so don't relay it
        // regardless.
        // LCOV_EXCL_START
        if (tx->isFlag(tfInnerBatchTxn))
        {
            XRPL_ASSERT(
                [&] {
                    auto const meta = view.txRead(txId).second;
                    return meta && meta->isFieldPresent(sfParentBatchID);
                }(),
                "Inner Batch transaction missing sfParentBatchID");
            return;
        }
        // LCOV_EXCL_STOP

        JLOG(j_.debug()) << "Relaying recovered tx " << txId;
        relays.push_back({
            .tx = std::move(tx),
            .firstSeenMs = txSeenMs(seen),
            .deferred = false,
            .toSkip = std::move(*toSkip),
        });
        ++counts.relayed;
    });
    // The TxRelay job sends, so accept does not wait on the overlay.
    if (!relays.empty())
        app.getOPs().relayTransactions(std::move(relays));
}

//------------------------------------------------------------------------------

void
OpenLedger::applyOpenTxs(
    Application& app,
    OpenView& view,
    ReadView const& check,
    OpenView const& from,
    OpenView const* except,
    OrderedTxs& retries,
    std::map<uint256, TxSeenTime>& retriedSeen,
    ApplyFlags flags,
    beast::Journal j,
    AcceptCounts& counts)
{
    auto const applyTx = [&](uint256 const& txId, Slice txn, TxSeenTime seen) {
        if (check.txExists(txId))
        {
            ++counts.skipped;
            return;
        }
        ++counts.reapplied;
        try
        {
            ++counts.deserialized;
            SerialIter sit(txn);
            auto const tx = std::make_shared<STTx const>(sit);
            if (applyOne(app, view, tx, true, flags, j) == Result::Retry)
            {
                retries.insert(tx);
                retriedSeen[txId] = seen;
            }
            else
            {
                // Also covers a disputed transaction the retries-first pass applied.
                view.keepTxSeen(txId, seen);
            }
        }
        catch (std::exception const& e)
        {
            JLOG(j.error()) << "OpenLedger::apply: Caught exception: " << e.what();
        }
    };
    if (except != nullptr)
    {
        from.visitTxsNotIn(*except, applyTx);
    }
    else
    {
        from.visitTxs(applyTx);
    }
}

void
OpenLedger::applyRetries(
    Application& app,
    OpenView& view,
    OrderedTxs& retries,
    ApplyFlags flags,
    beast::Journal j)
{
    bool retry = true;
    for (int pass = 0; pass < LEDGER_TOTAL_PASSES; ++pass)
    {
        int changes = 0;
        auto iter = retries.begin();
        while (iter != retries.end())
        {
            switch (applyOne(app, view, iter->second, retry, flags, j))
            {
                case Result::Success:
                    ++changes;
                    [[fallthrough]];
                case Result::Failure:
                    iter = retries.erase(iter);
                    break;
                case Result::Retry:
                    ++iter;
            }
        }
        // A non-retry pass made no changes
        if (changes == 0 && !retry)
            return;
        // Stop retriable passes
        if (changes == 0 || (pass >= LEDGER_RETRY_PASSES))
            retry = false;
    }

    // If there are any transactions left, we must have
    // tried them in at least one final pass
    XRPL_ASSERT(retries.empty() || !retry, "xrpl::OpenLedger::apply : valid retries");
}

std::shared_ptr<OpenView>
OpenLedger::create(Rules const& rules, std::shared_ptr<Ledger const> const& ledger)
{
    return std::make_shared<OpenView>(
        kOpenLedger, rules, std::make_shared<CachedLedger const>(ledger, cache_));
}

auto
OpenLedger::applyOne(
    Application& app,
    OpenView& view,
    std::shared_ptr<STTx const> const& tx,
    bool retry,
    ApplyFlags flags,
    beast::Journal j) -> Result
{
    if (retry)
        flags = flags | TapRetry;
    // If it's in anybody's proposed set, try to keep it in the ledger
    auto const result = xrpl::apply(app, view, *tx, flags, j);
    if (result.applied || result.ter == terQUEUED)
        return Result::Success;
    if (isTefFailure(result.ter) || isTemMalformed(result.ter) || isTelLocal(result.ter))
        return Result::Failure;
    return Result::Retry;
}

//------------------------------------------------------------------------------

std::string
debugTxstr(std::shared_ptr<STTx const> const& tx)
{
    std::stringstream ss;
    ss << tx->getTransactionID();
    return ss.str().substr(0, 4);
}

std::string
debugTostr(OrderedTxs const& set)
{
    std::stringstream ss;
    for (auto const& item : set)
        ss << debugTxstr(item.second) << ", ";
    return ss.str();
}

std::string
debugTostr(SHAMap const& set)
{
    std::stringstream ss;
    for (auto const& item : set)
    {
        try
        {
            SerialIter sit(item.slice());
            auto const tx = std::make_shared<STTx const>(sit);
            ss << debugTxstr(tx) << ", ";
        }
        catch (std::exception const& ex)
        {
            ss << "THROW:" << ex.what() << ", ";
        }
    }
    return ss.str();
}

std::string
debugTostr(std::shared_ptr<ReadView const> const& view)
{
    std::stringstream ss;
    for (auto const& item : view->txs)
        ss << debugTxstr(item.first) << ", ";
    return ss.str();
}

}  // namespace xrpl
