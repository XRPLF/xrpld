#pragma once

#include <xrpld/core/Config.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/CachedSLEs.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/shamap/SHAMap.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace xrpl {

// How many total extra passes we make
// We must ensure we make at least one non-retriable pass
#define LEDGER_TOTAL_PASSES 3

// How many extra retry passes we
// make if the previous retry pass made changes
#define LEDGER_RETRY_PASSES 1

using OrderedTxs = CanonicalTXSet;

//------------------------------------------------------------------------------

/**
 * Represents the open ledger.
 */
class OpenLedger
{
private:
    beast::Journal const j_;
    beast::Journal const perfJ_;
    CachedSLEs& cache_;
    std::mutex mutable acceptMutex_;
    std::mutex mutable modifyMutex_;
    std::mutex mutable currentMutex_;
    std::shared_ptr<OpenView const> current_;
    // Bumped each time accept() replaces current_; written under acceptMutex_ and currentMutex_.
    std::uint64_t generation_ = 0;

public:
    /**
     * Work counted by one accept() for its Perf `openaccept` line.
     */
    struct AcceptCounts
    {
        // Open transactions already in the closed ledger.
        std::size_t skipped = 0;
        // Open transactions applied to the new open view.
        std::size_t reapplied = 0;
        // Open transactions deserialized to be applied.
        std::size_t deserialized = 0;
        // Local transactions passed to TxQ::apply.
        std::size_t localsApplied = 0;
        // Local transactions not passed to TxQ::apply.
        std::size_t localsSkipped = 0;
        // Transactions relayed to peers.
        std::size_t relayed = 0;
        // Transactions of the new open view deserialized by the relay loop.
        std::size_t relayDeserialized = 0;
        // Open transactions in the snapshot applied outside modifyMutex_.
        std::size_t snapTxs = 0;
        // Open transactions added after the snapshot, applied under modifyMutex_.
        std::size_t deltaTxs = 0;
        // Whether the snapshot went through the access-set scheduler.
        bool parallel = false;
        // Groups the scheduler applied the snapshot in.
        std::size_t groups = 0;
    };

    /**
     * A new open view built by prepare() for accept() to finish and publish.
     */
    struct Prepared
    {
        // The closed ledger the view is built on.
        std::shared_ptr<Ledger const> ledger;
        // Whether `input` was applied before the open transactions.
        bool retriesFirst = false;
        // The caller's retries, for the rebuild when another accept replaced the open view.
        OrderedTxs input{uint256{}};
        // The new open view.
        std::shared_ptr<OpenView> next;
        // The open view whose transactions `next` holds.
        std::shared_ptr<OpenView const> snap;
        // Retriable transactions left for the retry passes.
        OrderedTxs retries{uint256{}};
        // First-seen times of the open transactions in `retries`.
        std::map<uint256, TxSeenTime> retriedSeen;
        AcceptCounts counts;
        // The generation of the open view `snap` was read as.
        std::uint64_t generation = 0;
        std::int64_t prepareUs = 0;
        std::int64_t snapUs = 0;
    };

    /**
     * Signature for modification functions.
     *
     * The modification function is called during
     * apply and modify with an OpenView to accumulate
     * changes and the Journal to use for logging.
     *
     * A return value of `true` informs OpenLedger
     * that changes were made. Always returning
     * `true` won't cause harm, but it may be
     * sub-optimal.
     */
    using ModifyType = std::function<bool(OpenView&, beast::Journal)>;

    OpenLedger() = delete;
    OpenLedger(OpenLedger const&) = delete;
    OpenLedger&
    operator=(OpenLedger const&) = delete;

    /**
     * Create a new open ledger object.
     *
     * @param ledger A closed ledger
     * @param perfJournal journal for the per-call timing lines of modify() and accept()
     */
    explicit OpenLedger(
        std::shared_ptr<Ledger const> const& ledger,
        CachedSLEs& cache,
        beast::Journal journal,
        beast::Journal perfJournal);

    /**
     * Returns `true` if there are no transactions.
     *
     * The behavior of ledger closing can be different
     * depending on whether or not transactions exist
     * in the open ledger.
     *
     * @note The value returned is only meaningful for
     *       that specific instant in time. An open,
     *       empty ledger can become non empty from
     *       subsequent modifications. Caller is
     *       responsible for synchronizing the meaning of
     *       the return value. A modify in progress is not
     *       counted until it publishes its view.
     */
    bool
    empty() const;

    /**
     * Returns a view to the current open ledger.
     *
     * Thread safety:
     *     Can be called concurrently from any thread.
     *
     * Effects:
     *     The caller is given ownership of a
     *     non-modifiable snapshot of the open ledger
     *     at the time of the call.
     */
    std::shared_ptr<OpenView const>
    current() const;

    /**
     * Modify the open ledger
     *
     * Thread safety:
     *     Can be called concurrently from any thread.
     *
     * If `f` returns `true`, the changes made in the
     * OpenView will be published to the open ledger.
     *
     * @return `true` if the open view was changed
     */
    bool
    modify(ModifyType const& f);

    /**
     * Build a new open view on a closed ledger from a snapshot of the open view.
     *
     * Thread safety:
     *     Can be called concurrently from any thread. It holds no lock while it builds, so
     *     a caller may run it before taking the master lock.
     *
     * Effects:
     *
     *     A new open view based on `ledger` is created, and `retries` is applied first
     *     when `retriesFirst` is set.
     *
     *     The transactions of a snapshot of the open view that `ledger` does not hold are
     *     applied to the new view: through the access-set scheduler when `[parallel_apply]`
     *     is enabled, nothing was applied first and the snapshot holds no Batch; otherwise
     *     one at a time in key order. Retriable ones go to the prepared `retries`.
     *
     * @param rules The rules for the open ledger
     * @param ledger A new closed ledger
     * @return the new view, for accept(app, prepared, ...) to finish
     */
    Prepared
    prepare(
        Application& app,
        Rules const& rules,
        std::shared_ptr<Ledger const> const& ledger,
        bool retriesFirst,
        OrderedTxs const& retries,
        ApplyFlags flags);

    /**
     * Finish a view built by prepare() and publish it.
     *
     * Thread safety:
     *     Can be called concurrently from any thread;
     *     calls run one at a time.
     *
     * Effects:
     *
     *     Under the modify lock, the transactions added to the open view since the
     *     snapshot are applied to the prepared view in key order, then the retry passes
     *     run. When another accept replaced the open view after prepare() read it, the
     *     view is instead rebuilt from the current open view one transaction at a time,
     *     as accept() with the same arguments would.
     *
     *     The list of local transactions are applied
     *     to the new open view.
     *
     *     The optional modify function f is called
     *     to perform further modifications to the
     *     open view, atomically. Changes made in
     *     the modify function are not visible to
     *     callers until accept() returns.
     *
     *     Any failed, retriable transactions are left
     *     in `prepared.retries` for the caller.
     *
     *     The current view is atomically set to the
     *     new open view.
     */
    void
    accept(
        Application& app,
        Prepared& prepared,
        OrderedTxs const& locals,
        ApplyFlags flags,
        std::string_view suffix = "",
        ModifyType const& f = {});

    /**
     * Accept a new ledger: prepare(), then accept(app, prepared, ...).
     *
     * Any failed, retriable transactions are left in `retries` for the caller.
     *
     * @param rules The rules for the open ledger
     * @param ledger A new closed ledger
     */
    void
    accept(
        Application& app,
        Rules const& rules,
        std::shared_ptr<Ledger const> const& ledger,
        OrderedTxs const& locals,
        bool retriesFirst,
        OrderedTxs& retries,
        ApplyFlags flags,
        std::string_view suffix = "",
        ModifyType const& f = {});

private:
    /**
     * Apply each transaction of `from` that neither `check` nor `except` holds to `view`, in
     * key order.
     *
     * A transaction `check` or `except` holds is skipped before it is deserialized. A
     * retriable failure goes to `retries` and its first-seen time in `from` to
     * `retriedSeen`; every other transaction `view` holds keeps its first-seen time in
     * `from` if that is earlier.
     */
    static void
    applyOpenTxs(
        Application& app,
        OpenView& view,
        ReadView const& check,
        OpenView const& from,
        OpenView const* except,
        OrderedTxs& retries,
        std::map<uint256, TxSeenTime>& retriedSeen,
        ApplyFlags flags,
        beast::Journal j,
        AcceptCounts& counts);

    /**
     * Apply the open transaction `tx` to `view` with retry.
     *
     * A retriable failure goes to `retries` and `seen` to `retriedSeen`; otherwise `view`
     * keeps `seen` as the transaction's first-seen time if it holds the transaction.
     */
    static void
    applyOpenTx(
        Application& app,
        OpenView& view,
        uint256 const& txId,
        std::shared_ptr<STTx const> const& tx,
        TxSeenTime seen,
        OrderedTxs& retries,
        std::map<uint256, TxSeenTime>& retriedSeen,
        ApplyFlags flags,
        beast::Journal j);

    /**
     * Apply each transaction of `from` that `ledger` does not hold to the empty `view`
     * through the access-set scheduler, as one retry pass in key order would.
     *
     * When one of them is a Batch they are applied one at a time in key order instead.
     * Outcomes go to `retries`, `retriedSeen` and the first-seen times of `view` as
     * applyOpenTxs() records them.
     */
    void
    applyOpenTxsScheduled(
        Application& app,
        OpenView& view,
        std::shared_ptr<Ledger const> const& ledger,
        OpenView const& from,
        OrderedTxs& retries,
        std::map<uint256, TxSeenTime>& retriedSeen,
        beast::Journal j,
        AcceptCounts& counts);

    /**
     * Retry `retries` against `view` in up to LEDGER_TOTAL_PASSES passes.
     *
     * This has the retry logic used for consensus and building the open ledger. Applied
     * and failed transactions leave `retries`; the retriable ones stay.
     */
    static void
    applyRetries(
        Application& app,
        OpenView& view,
        OrderedTxs& retries,
        ApplyFlags flags,
        beast::Journal j);

    /**
     * Hand each transaction of `view` the HashRouter has not relayed recently to the TxRelay job.
     *
     * A transaction is deserialized only when it is due for relay.
     */
    void
    relay(Application& app, OpenView const& view, AcceptCounts& counts) const;

    enum class Result { Success, Failure, Retry };

    std::shared_ptr<OpenView>
    create(Rules const& rules, std::shared_ptr<Ledger const> const& ledger);

    static Result
    applyOne(
        Application& app,
        OpenView& view,
        std::shared_ptr<STTx const> const& tx,
        bool retry,
        ApplyFlags flags,
        beast::Journal j);
};

//------------------------------------------------------------------------------

// For debug logging

std::string
debugTxstr(std::shared_ptr<STTx const> const& tx);

std::string
debugTostr(OrderedTxs const& set);

std::string
debugTostr(SHAMap const& set);

std::string
debugTostr(std::shared_ptr<ReadView const> const& view);

}  // namespace xrpl
