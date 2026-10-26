#pragma once

#include <xrpl/basics/chrono.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/protocol/Protocol.h>

#include <cstdint>
#include <memory>
#include <set>

namespace xrpl {

class Application;
class CanonicalTXSet;
class Ledger;
class LedgerReplay;
class SHAMap;

/**
 * Wall time of the steps of buildLedger.
 */
struct BuildLedgerTimes
{
    /**
     * Microseconds in the first apply pass over the consensus transactions.
     */
    std::int64_t pass0Us = 0;
    /**
     * Microseconds in OpenView::apply, writing the applied view into the ledger.
     */
    std::int64_t accumApplyUs = 0;
    /**
     * Microseconds hashing the state and transaction maps and handing their
     * nodes to the NodeStore.
     */
    std::int64_t flushUs = 0;
};

/**
 * Build a new ledger by applying consensus transactions
 *
 * Build a new ledger by applying a set of transactions accepted as part of
 * consensus.
 *
 * The nodes of the new maps are handed to the NodeStore with
 * NodeStore::Database::storeDeferred(): fetchable at once, written to the
 * backend by the caller's NodeStore::Database::writeDeferred().
 *
 * @param parent The ledger to apply transactions to
 * @param closeTime The time the ledger closed
 * @param closeTimeCorrect Whether consensus agreed on close time
 * @param closeResolution Resolution used to determine consensus close time
 * @param app Handle to application instance
 * @param txs On entry, transactions to apply; on exit, transactions that must
 *            be retried in next round.
 * @param failedTxs Populated with transactions that failed in this round
 * @param j Journal to use for logging
 * @param times When set, receives the time of its steps
 * @return The newly built ledger
 */
std::shared_ptr<Ledger>
buildLedger(
    std::shared_ptr<Ledger const> const& parent,
    NetClock::time_point closeTime,
    bool const closeTimeCorrect,
    NetClock::duration closeResolution,
    Application& app,
    CanonicalTXSet& txns,
    std::set<TxID>& failedTxs,
    beast::Journal j,
    BuildLedgerTimes* times = nullptr);

/**
 * Build a new ledger by replaying transactions
 *
 * Build a new ledger by replaying transactions accepted into a prior ledger.
 *
 * @param replayData Data of the ledger to replay
 * @param applyFlags Flags to use when applying transactions
 * @param app Handle to application instance
 * @param j Journal to use for logging
 * @param times When set, receives the time of the steps after the apply
 * @return The newly built ledger
 */
std::shared_ptr<Ledger>
buildLedger(
    LedgerReplay const& replayData,
    ApplyFlags applyFlags,
    Application& app,
    beast::Journal j,
    BuildLedgerTimes* times = nullptr);

}  // namespace xrpl
