#include <xrpl/tx/Schedule.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/AccessSet.h>
#include <xrpl/tx/apply.h>
#include <xrpl/tx/applySteps.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xrpl {

namespace {

// Disjoint-set (union-find) with path compression + union by size.
class UnionFind
{
public:
    explicit UnionFind(std::size_t n) : parent_(n), size_(n, 1)
    {
        std::ranges::iota(parent_, std::size_t{0});
    }

    std::size_t
    find(std::size_t x)
    {
        while (parent_[x] != x)
            x = parent_[x] = parent_[parent_[x]];
        return x;
    }

    void
    unite(std::size_t a, std::size_t b)
    {
        a = find(a);
        b = find(b);
        if (a == b)
            return;
        if (size_[a] < size_[b])
            std::swap(a, b);
        parent_[b] = a;
        size_[a] += size_[b];
    }

private:
    std::vector<std::size_t> parent_;
    std::vector<std::size_t> size_;
};

}  // namespace

Schedule
scheduleApply(std::vector<std::shared_ptr<STTx const>> const& txns, ReadView const& base)
{
    Schedule sched;

    std::vector<AccessSet> access;
    access.reserve(txns.size());
    bool anyGlobal = false;
    for (auto const& tx : txns)
    {
        access.push_back(accessSetOf(*tx, base));
        anyGlobal = anyGlobal || access.back().touchesGlobal;
    }

    // Conservative fallback: any global-touching (or pseudo) transaction forces
    // a single serial ordering. Correctness over throughput on flag ledgers.
    if (anyGlobal)
    {
        sched.fullySerial = true;
        sched.serial = txns;
        return sched;
    }

    // Union transactions that share any declared ledger entry. An inverted
    // index (key -> first transaction seen touching it) makes this near-linear
    // in the total number of declared keys, rather than O(n^2) pairwise.
    UnionFind uf(txns.size());
    std::size_t declared = 0;
    for (auto const& a : access)
        a.forEachKey([&declared](uint256 const&) { ++declared; });
    std::unordered_map<uint256, std::size_t, beast::Uhash<>> ownerOfKey;
    ownerOfKey.reserve(declared);
    for (std::size_t i = 0; i < access.size(); ++i)
    {
        access[i].forEachKey([&](uint256 const& key) {
            auto const [it, inserted] = ownerOfKey.try_emplace(key, i);
            if (!inserted)
                uf.unite(i, it->second);
        });
    }

    // Collect components. Iterating i ascending preserves canonical order within
    // each group; groups are then ordered deterministically by the transaction
    // id of their first (lowest canonical index) member.
    static constexpr auto kNoGroup = static_cast<std::size_t>(-1);
    std::vector<std::size_t> groupOfRoot(txns.size(), kNoGroup);
    for (std::size_t i = 0; i < txns.size(); ++i)
    {
        auto& g = groupOfRoot[uf.find(i)];
        if (g == kNoGroup)
        {
            g = sched.groups.size();
            sched.groups.emplace_back();
        }
        sched.groups[g].positions.push_back(i);
        sched.groups[g].txns.push_back(txns[i]);
    }

    // Deterministic group order: by the transaction ID of each group's first
    // member.
    std::ranges::sort(
        sched.groups,

        [](ConflictGroup const& a, ConflictGroup const& b) {
            return a.txns.front()->getTransactionID() < b.txns.front()->getTransactionID();
        });

    return sched;
}

namespace {

// One group applied in isolation: its view over the closed snapshot (holding
// the not-yet-merged write-set) and the outcome of each of its transactions.
struct GroupResult
{
    OpenView view;
    std::vector<ApplyTransactionResult> outcomes;
};

// Apply a group's transactions in order into a fresh view over `closed`. Reads
// only `closed`, so this is independent of every other group.
GroupResult
applyGroupIsolated(
    ServiceRegistry& registry,
    ReadView const& closed,
    std::vector<std::shared_ptr<STTx const>> const& group,
    bool retryAssured,
    beast::Journal j)
{
    GroupResult result{.view = OpenView(&closed), .outcomes = {}};
    result.outcomes.reserve(group.size());
    for (auto const& tx : group)
    {
        result.outcomes.push_back(
            applyTransaction(registry, result.view, *tx, retryAssured, TapNone, j));
    }
    return result;
}

// Metadata `meta` decoded, given TransactionIndex `index`, and re-encoded.
std::shared_ptr<Serializer const>
reEncodedWithIndex(Serializer const& meta, std::uint32_t index)
{
    STObject obj(SerialIter{meta.slice()}, sfTransactionMetaData);
    obj.setFieldU32(sfTransactionIndex, index);
    auto out = std::make_shared<Serializer>();
    obj.add(*out);
    return out;
}

// Metadata `meta` with its TransactionIndex set to `index`. Serialized metadata
// orders fields by type then field code, so TransactionIndex (UInt32, field
// 28) leads with header bytes 0x20 0x1C; the index is patched in place there,
// else the object is re-encoded.
std::shared_ptr<Serializer const>
withTransactionIndex(Serializer const& meta, std::uint32_t index)
{
    static constexpr std::array<std::uint8_t, 2> kIndexHeader{0x20, 0x1C};
    if (meta.size() < kIndexHeader.size() + sizeof(index) ||
        !std::equal(kIndexHeader.begin(), kIndexHeader.end(), meta.peekData().begin()))
        return reEncodedWithIndex(meta, index);

    auto out = std::make_shared<Serializer>(meta.data(), meta.size());
    auto& bytes = out->modData();
    for (std::size_t i = 0; i < sizeof(index); ++i)
    {
        bytes[kIndexHeader.size() + i] =
            static_cast<std::uint8_t>(index >> (8 * (sizeof(index) - 1 - i)));
    }
    XRPL_ASSERT(
        out->peekData() == reEncodedWithIndex(meta, index)->peekData(),
        "xrpl::withTransactionIndex : in-place patch matches re-encoding");
    return out;
}

// Forwards a group view's writes to the merge target, rewriting each
// transaction's metadata to carry its TransactionIndex from `indices`.
class IndexingTxsView final : public TxsRawView
{
public:
    IndexingTxsView(
        TxsRawView& to,
        std::unordered_map<uint256, std::uint32_t, beast::Uhash<>> const& indices)
        : to_(to), indices_(indices)
    {
    }

    void
    rawErase(SLE::Ref sle) override
    {
        to_.rawErase(sle);
    }

    void
    rawInsert(SLE::Ref sle) override
    {
        to_.rawInsert(sle);
    }

    void
    rawReplace(SLE::Ref sle) override
    {
        to_.rawReplace(sle);
    }

    void
    rawDestroyXRP(XRPAmount const& fee) override
    {
        to_.rawDestroyXRP(fee);
    }

    void
    rawTxInsert(
        ReadView::key_type const& key,
        std::shared_ptr<Serializer const> const& txn,
        std::shared_ptr<Serializer const> const& metaData) override
    {
        auto const it = indices_.find(key);
        XRPL_ASSERT(
            it != indices_.end() && metaData,
            "xrpl::IndexingTxsView::rawTxInsert : applied transaction with metadata");
        if (it == indices_.end() || !metaData)
        {
            to_.rawTxInsert(key, txn, metaData);
            return;
        }
        to_.rawTxInsert(key, txn, withTransactionIndex(*metaData, it->second));
    }

private:
    TxsRawView& to_;
    std::unordered_map<uint256, std::uint32_t, beast::Uhash<>> const& indices_;
};

// Records the key of every ledger entry a view writes; transactions are ignored.
class WrittenKeys final : public TxsRawView
{
public:
    std::vector<uint256> keys;

    void
    rawErase(SLE::Ref sle) override
    {
        keys.push_back(sle->key());
    }

    void
    rawInsert(SLE::Ref sle) override
    {
        keys.push_back(sle->key());
    }

    void
    rawReplace(SLE::Ref sle) override
    {
        keys.push_back(sle->key());
    }

    void
    rawDestroyXRP(XRPAmount const&) override
    {
    }

    void
    rawTxInsert(
        ReadView::key_type const&,
        std::shared_ptr<Serializer const> const&,
        std::shared_ptr<Serializer const> const&) override
    {
    }
};

// True if two groups wrote the same ledger entry. Declared access sets leave
// out directory pages, so an under-declared owner directory shows up here.
bool
writeSetsOverlap(std::vector<std::unique_ptr<GroupResult>> const& slots)
{
    std::unordered_map<uint256, std::size_t, beast::Uhash<>> writer;
    for (std::size_t g = 0; g < slots.size(); ++g)
    {
        WrittenKeys written;
        slots[g]->view.apply(written);
        for (auto const& key : written.keys)
        {
            auto const [it, inserted] = writer.try_emplace(key, g);
            if (!inserted && it->second != g)
                return true;
        }
    }
    return false;
}

}  // namespace

ScheduledApplyResult
applySchedule(
    ServiceRegistry& registry,
    ReadView const& closed,
    TxsRawView& to,
    Schedule const& sched,
    bool retryAssured,
    beast::Journal j,
    unsigned workers)
{
    ScheduledApplyResult res;
    res.outcomes.resize(sched.size(), ApplyTransactionResult::Retry);

    // The input in its original order.
    std::vector<std::shared_ptr<STTx const>> serialOrder = sched.serial;
    if (!sched.fullySerial)
    {
        serialOrder.resize(sched.size());
        for (auto const& group : sched.groups)
        {
            for (std::size_t k = 0; k < group.positions.size(); ++k)
                serialOrder[group.positions[k]] = group.txns[k];
        }
    }

    // Serial fallback: the whole input in one view, in input order.
    auto const applySerially = [&]() {
        auto group = applyGroupIsolated(registry, closed, serialOrder, retryAssured, j);
        group.view.apply(to);
        res.fullySerial = true;
        res.groupCount = 1;
        res.outcomes = std::move(group.outcomes);
        res.applied = static_cast<std::size_t>(
            std::ranges::count(res.outcomes, ApplyTransactionResult::Success));
        return res;
    };

    if (sched.fullySerial)
        return applySerially();

    res.groupCount = sched.groups.size();

    // Apply each group in isolation. Results go into index-keyed slots so the
    // merge below follows the deterministic group order, not completion order.
    std::vector<std::unique_ptr<GroupResult>> slots(sched.groups.size());
    auto const applyGroup = [&](std::size_t i) {
        slots[i] = std::make_unique<GroupResult>(
            applyGroupIsolated(registry, closed, sched.groups[i].txns, retryAssured, j));
    };

    auto stepStart = std::chrono::steady_clock::now();
    unsigned const nThreads =
        std::min<unsigned>(std::max<unsigned>(workers, 1u), static_cast<unsigned>(slots.size()));

    if (nThreads <= 1)
    {
        for (std::size_t i = 0; i < sched.groups.size(); ++i)
            applyGroup(i);
    }
    else
    {
        std::atomic<std::size_t> next{0};
        auto worker = [&]() {
            for (std::size_t i = next.fetch_add(1); i < sched.groups.size(); i = next.fetch_add(1))
                applyGroup(i);
        };
        std::vector<std::thread> pool;
        pool.reserve(nThreads);
        for (unsigned t = 0; t < nThreads; ++t)
            pool.emplace_back(worker);
        for (auto& th : pool)
            th.join();
    }
    res.groupsUs = perf::elapsedUs(stepStart);

    stepStart = std::chrono::steady_clock::now();
    if (writeSetsOverlap(slots))
    {
        JLOG(j.warn()) << "applySchedule: groups wrote the same ledger entry; applying serially";
        return applySerially();
    }
    res.overlapUs = perf::elapsedUs(stepStart);

    stepStart = std::chrono::steady_clock::now();

    for (std::size_t g = 0; g < sched.groups.size(); ++g)
    {
        auto const& positions = sched.groups[g].positions;
        auto const& outcomes = slots[g]->outcomes;
        for (std::size_t k = 0; k < positions.size(); ++k)
            res.outcomes[positions[k]] = outcomes[k];
    }

    // A serial pass gives each applied transaction the next TransactionIndex,
    // so its index is its rank, in input order, among those that applied.
    std::unordered_map<uint256, std::uint32_t, beast::Uhash<>> indices;
    auto const firstIndex = static_cast<std::uint32_t>(OpenView(&closed).txCount());
    for (std::size_t pos = 0; pos < serialOrder.size(); ++pos)
    {
        if (res.outcomes[pos] == ApplyTransactionResult::Success)
        {
            indices.emplace(
                serialOrder[pos]->getTransactionID(),
                firstIndex + static_cast<std::uint32_t>(res.applied++));
        }
    }

    // Merge the disjoint write-sets into the target in fixed group order.
    IndexingTxsView target(to, indices);
    for (auto const& slot : slots)
        slot->view.apply(target);
    res.mergeUs = perf::elapsedUs(stepStart);

    res.views = std::make_shared<std::vector<std::unique_ptr<GroupResult>>>(std::move(slots));
    return res;
}

ScheduledApplyResult
applyScheduled(
    ServiceRegistry& registry,
    ReadView const& closed,
    TxsRawView& to,
    std::vector<std::shared_ptr<STTx const>> const& txns,
    beast::Journal j,
    unsigned workers)
{
    return applySchedule(registry, closed, to, scheduleApply(txns, closed), false, j, workers);
}

bool
parallelApplyEnabledFrom(char const* value)
{
    return value == nullptr || std::string_view{value} != "0";
}

}  // namespace xrpl
