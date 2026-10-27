#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/tx/apply.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

namespace xrpl {

class ServiceRegistry;

/**
 * A maximal set of transactions of one wave that conflict (transitively) with
 * each other.
 *
 * The transactions are held in canonical (input) order, which is significant:
 * within a group they must be applied serially in this order. Two distinct
 * groups of the same wave are independent by construction — their declared
 * access sets are disjoint — so they may be applied concurrently, and the order
 * in which they are applied does not affect the resulting state.
 */
struct ConflictGroup
{
    std::vector<std::shared_ptr<STTx const>> txns;
    /**
     * Index in the scheduled (canonical) input of each entry of `txns`.
     */
    std::vector<std::size_t> positions;
};

/**
 * A run of consecutive input transactions partitioned into independent groups.
 *
 * A wave applies after every wave before it, so its transactions see the
 * earlier waves' writes, exactly as a serial pass over the whole input would.
 */
struct ScheduleWave
{
    /**
     * The wave's groups are `Schedule::groups[firstGroup, endGroup)`.
     */
    std::size_t firstGroup = 0;
    std::size_t endGroup = 0;
    /**
     * The wave holds the input transactions at positions [firstPosition, endPosition).
     */
    std::size_t firstPosition = 0;
    std::size_t endPosition = 0;
    /**
     * Every distinct ledger entry key the wave's transactions declare, in the
     * order first declared.
     */
    std::vector<uint256> keys;
    /**
     * The index in `keys` of each declared key.
     */
    std::unordered_map<uint256, std::size_t, beast::Uhash<>> keyIndex;
};

/**
 * The partitioning of a canonically-ordered transaction set for parallel
 * application.
 *
 * Either the set was partitioned into `waves` of independent `groups` (the
 * parallel case), or scheduling fell back to a single serial ordering in
 * `serial` (the conservative case — see `scheduleApply`). Exactly one of the
 * two is populated; `fullySerial` says which.
 */
struct Schedule
{
    /**
     * The groups of every wave, wave after wave.
     */
    std::vector<ConflictGroup> groups;
    /**
     * The waves in input order; empty when `fullySerial` or the input is empty.
     */
    std::vector<ScheduleWave> waves;
    std::vector<std::shared_ptr<STTx const>> serial;
    bool fullySerial = false;

    /**
     * Total transactions scheduled, across groups or the serial list.
     */
    [[nodiscard]] std::size_t
    size() const
    {
        if (fullySerial)
            return serial.size();
        std::size_t n = 0;
        for (auto const& g : groups)
            n += g.txns.size();
        return n;
    }
};

/**
 * Partition a canonically-ordered transaction set into waves of independent
 * groups by static access-set conflict, for parallel application.
 *
 * For each transaction, `accessSetOf` is consulted against `base` (the closed
 * -ledger snapshot the round applies to). Transactions of a wave are merged
 * into the same group iff their access sets conflict — i.e. they share any
 * declared ledger entry, or (implicitly, via the access set) act on the same
 * account.
 *
 * Transactions are taken in input order. One that would make its group hold
 * more than `maxGroup` transactions ends the current wave and starts the next,
 * whose groups hold only the transactions from it on. Conflicts join payments
 * between random accounts into one group once a set holds enough of them; the
 * cap keeps a group, which applies on one thread, from serializing the pass.
 *
 * If ANY transaction declares `touchesGlobal` (a pseudo-transaction such as
 * SetFee/EnableAmendment/UNLModify, or any not-yet-migrated transactor), the
 * schedule falls back to fully serial in canonical order. This is the
 * conservative flag-ledger handling: correctness over throughput, at a cost of
 * ~1/256 of ledgers. A later version may apply the global transactions first
 * and parallelize the remainder.
 *
 * Deterministic: identical input yields an identical schedule (the groups of a
 * wave are ordered by the transaction ID of their first member, transactions
 * within a group keep canonical order). Applies nothing and reads only `base`.
 *
 * @param txns     transactions in canonical order.
 * @param base     the closed-ledger snapshot the access sets are read against.
 * @param maxGroup the most transactions a group may hold before a wave ends;
 *                 a transaction alone in its wave exceeds it only if it is 0.
 */
Schedule
scheduleApply(
    std::vector<std::shared_ptr<STTx const>> const& txns,
    ReadView const& base,
    std::size_t maxGroup = std::numeric_limits<std::size_t>::max());

/**
 * The `maxGroup` for scheduleApply of `txCount` transactions applied by
 * `workers` threads.
 *
 * @return no cap for one worker; otherwise an eighth of a worker's share of
 *         the transactions, and at least 256.
 */
[[nodiscard]] std::size_t
scheduleGroupCap(std::size_t txCount, unsigned workers);

/**
 * Outcome of applySchedule / applyScheduled.
 */
struct ScheduledApplyResult
{
    std::size_t groupCount = 0;  // groups across every wave (1 if fully serial)
    std::size_t applied = 0;     // transactions that applied successfully
    bool fullySerial = false;
    /**
     * applyTransaction's result for each input transaction, by input index.
     */
    std::vector<ApplyTransactionResult> outcomes;
    /**
     * Microseconds reading the declared entries, applying the groups, checking
     * their write-sets for overlap and merging them into the target; zero for a
     * step the call did not take.
     */
    std::int64_t fillUs = 0;
    std::int64_t groupsUs = 0;
    std::int64_t overlapUs = 0;
    std::int64_t mergeUs = 0;
    /**
     * The groups' views once merged, and the view of the declared entries
     * they read, for the caller to destroy where it chooses; null when no
     * group views were kept.
     */
    std::shared_ptr<void const> views;
};

/**
 * Apply a schedule produced by `scheduleApply` as one apply pass.
 *
 * Each transaction goes through `applyTransaction` with `retryAssured`, exactly
 * as one pass of the serial consensus apply loop would, and its result is
 * reported in `outcomes`. The waves apply one after another; each reads
 * `closed` with the earlier waves' writes. Each ledger entry a wave declares is
 * read once, up to `workers` threads at a time, before any of its groups
 * applies; the groups' reads of those entries are then served from that map.
 * The independent groups of a wave are applied in their own `OpenView`, up to
 * `workers` at a time, and their write-sets are merged in fixed group order,
 * into `to` for a single wave and otherwise into a view that reaches `to` after
 * the last wave. If two groups of a wave wrote the same ledger entry (an access
 * set that missed an entry, such as a directory page), the group results are
 * discarded and the whole input is applied serially instead; `fullySerial` is
 * then true.
 *
 * Every applied transaction's metadata carries the TransactionIndex a serial
 * pass over a fresh view of `closed` would give it: its rank, in input order,
 * among the transactions that applied. The ledger written to `to` is therefore
 * byte-identical to the serial pass, transaction tree included.
 *
 * @param registry     service registry used by the apply pipeline.
 * @param closed       the immutable snapshot the schedule was computed against.
 * @param to           the target receiving the merged writes and transactions.
 * @param sched        the schedule from `scheduleApply(txns, closed)`.
 * @param retryAssured passed to `applyTransaction` for every transaction.
 * @param j            journal.
 * @param workers      max concurrent threads reading the declared entries and
 *                     applying groups.
 */
ScheduledApplyResult
applySchedule(
    ServiceRegistry& registry,
    ReadView const& closed,
    TxsRawView& to,
    Schedule const& sched,
    bool retryAssured,
    beast::Journal j,
    unsigned workers = 1);

/**
 * Apply a canonically-ordered transaction set via its schedule.
 *
 * Equivalent to `applySchedule(registry, closed, to, scheduleApply(txns,
 * closed), false, j, workers)`. Schedules `txns` (see `scheduleApply`), then applies each
 * independent group in its own `OpenView` layered over the immutable `closed` snapshot, and merges
 * the per-group write-sets into `to`. Because distinct groups have disjoint access sets, their
 * write-sets are disjoint and the merge is order-independent — so the resulting state in `to` is
 * byte-identical to a serial canonical apply. (That equivalence is what the differential test
 * asserts, and it is the correctness contract a parallel executor relies on.)
 *
 * `workers` controls concurrency of the per-group apply phase:
 *   - `workers <= 1`: groups applied sequentially (deterministic baseline).
 *   - `workers > 1`: up to `workers` groups apply concurrently, each in its own
 *     view over the immutable `closed` snapshot; the write-sets are then merged
 *     into `to` sequentially in deterministic group order.
 * The result is identical for any `workers` value (the merge is order-
 * independent because groups are disjoint, and is performed in a fixed order).
 *
 * NOTE on the threaded path: it is correct by construction here, but it is NOT
 * certified for production consensus use. A non-deterministic apply forks the
 * network, so before the threaded path may be trusted it needs ThreadSanitizer
 * clean runs, adversarial scheduling (Antithesis), and a mainnet-history replay
 * differential — none of which a unit test establishes. The concurrent reads
 * of `closed` and the shared `registry` are the surfaces that must be cleared.
 *
 * @param registry service registry used by the apply pipeline.
 * @param closed   the immutable closed-ledger snapshot to read and schedule against.
 * @param to       the target ledger receiving the merged writes.
 * @param txns     transactions in canonical order.
 * @param j        journal.
 * @param workers  max concurrent group-apply threads (default 1 = sequential).
 */
ScheduledApplyResult
applyScheduled(
    ServiceRegistry& registry,
    ReadView const& closed,
    TxsRawView& to,
    std::vector<std::shared_ptr<STTx const>> const& txns,
    beast::Journal j,
    unsigned workers = 1);

/**
 * Whether parallel apply is on for an XRPL_PARALLEL_APPLY value.
 *
 * @param value the variable's value, or nullptr when it is unset.
 * @return true unless the value is "0".
 */
bool
parallelApplyEnabledFrom(char const* value);

}  // namespace xrpl
