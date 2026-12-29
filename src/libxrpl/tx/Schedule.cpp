#include <xrpl/tx/Schedule.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/runOnThreads.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/OwnerCounts.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/AccessSet.h>
#include <xrpl/tx/apply.h>
#include <xrpl/tx/applySteps.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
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

    // Members of the set whose root is `root`.
    [[nodiscard]] std::size_t
    size(std::size_t root) const
    {
        return size_[root];
    }

private:
    std::vector<std::size_t> parent_;
    std::vector<std::size_t> size_;
};

}  // namespace

Schedule
scheduleApply(
    std::vector<std::shared_ptr<STTx const>> const& txns,
    ReadView const& base,
    std::size_t maxGroup)
{
    Schedule sched;

    std::vector<AccessSet> access;
    access.reserve(txns.size());
    for (auto const& tx : txns)
        access.push_back(accessSetOf(*tx, base));

    // Union transactions of a wave that share any declared ledger entry. An
    // inverted index (key -> its slot in the wave's keys, whose first declaring
    // transaction is kept) makes this near-linear in the total number of
    // declared keys, rather than O(n^2) pairwise.
    std::size_t declared = 0;
    for (auto const& a : access)
        a.forEachKey([&declared](uint256 const&) { ++declared; });

    static constexpr auto kNoGroup = static_cast<std::size_t>(-1);
    UnionFind uf(txns.size());
    std::vector<std::size_t> groupOfRoot(txns.size(), kNoGroup);
    std::vector<std::size_t> firstDeclarer;
    std::vector<std::size_t> joined;
    ScheduleWave wave;

    // Collect the wave's components into groups. Iterating i ascending
    // preserves canonical order within each group; the wave's groups are then
    // ordered deterministically by the transaction id of their first (lowest
    // canonical index) member.
    auto const closeWave = [&](std::size_t end) {
        wave.endPosition = end;
        wave.firstGroup = sched.groups.size();
        for (auto i = wave.firstPosition; i < end; ++i)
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
        wave.endGroup = sched.groups.size();
        std::ranges::sort(
            std::ranges::subrange(
                sched.groups.begin() + static_cast<std::ptrdiff_t>(wave.firstGroup),
                sched.groups.end()),
            [](ConflictGroup const& a, ConflictGroup const& b) {
                return a.txns.front()->getTransactionID() < b.txns.front()->getTransactionID();
            });
        sched.waves.push_back(std::move(wave));
        wave = ScheduleWave{};
        wave.firstPosition = end;
        firstDeclarer.clear();
    };

    wave.keyIndex.reserve(declared);
    wave.keys.reserve(declared);
    firstDeclarer.reserve(declared);
    bool globalWave = false;
    for (std::size_t i = 0; i < access.size(); ++i)
    {
        // A run of global transactions is one group of a wave of its own, so it applies after
        // every transaction before it and before every transaction after it.
        bool const global = access[i].touchesGlobal;
        if (global != globalWave && i > wave.firstPosition)
            closeWave(i);
        globalWave = global;
        if (global)
        {
            if (i > wave.firstPosition)
                uf.unite(i, wave.firstPosition);
            continue;
        }

        // The groups transaction i joins, and the size of the group it would make.
        joined.clear();
        access[i].forEachKey([&](uint256 const& key) {
            if (auto const it = wave.keyIndex.find(key); it != wave.keyIndex.end())
                joined.push_back(uf.find(firstDeclarer[it->second]));
        });
        std::ranges::sort(joined);
        auto const distinct = std::ranges::unique(joined);
        std::size_t merged = 1;
        for (auto it = joined.begin(); it != distinct.begin(); ++it)
            merged += uf.size(*it);
        if (merged > maxGroup && i > wave.firstPosition)
            closeWave(i);

        access[i].forEachKey([&](uint256 const& key) {
            auto const [it, inserted] = wave.keyIndex.try_emplace(key, wave.keys.size());
            if (inserted)
            {
                wave.keys.push_back(key);
                firstDeclarer.push_back(i);
            }
            else
            {
                uf.unite(i, firstDeclarer[it->second]);
            }
        });
    }
    if (!txns.empty())
        closeWave(txns.size());

    return sched;
}

std::size_t
scheduleGroupCap(std::size_t txCount, unsigned workers)
{
    static constexpr std::size_t kGroupsPerWorkerShare = 8;
    static constexpr std::size_t kMinGroupCap = 256;
    if (workers <= 1)
        return std::numeric_limits<std::size_t>::max();
    auto const per = kGroupsPerWorkerShare * workers;
    return std::max(kMinGroupCap, (txCount + per - 1) / per);
}

namespace {

// Declared keys each thread reads from the base per claim while filling a DeclaredReadView.
constexpr std::size_t kFillChunk = 256;

// `base` with a wave's declared ledger entries read once: read() and exists() of a declared key
// answer from the filled slot without locking or reading `base`; every other call goes to
// `base`. Valid while `base` does not change, as during the wave's apply.
class DeclaredReadView final : public ReadView
{
public:
    DeclaredReadView(ReadView const& base, ScheduleWave const& wave)
        : base_(base), wave_(wave), sles_(wave.keys.size())
    {
    }

    // Reads the declared entries [first, last) from the base in one batch; disjoint ranges may
    // fill at once.
    void
    fill(std::size_t first, std::size_t last)
    {
        base_.readBatch(
            std::span{wave_.keys}.subspan(first, last - first),
            std::span{sles_}.subspan(first, last - first));
    }

    [[nodiscard]] LedgerHeader const&
    header() const override
    {
        return base_.header();
    }

    [[nodiscard]] bool
    open() const override
    {
        return base_.open();
    }

    [[nodiscard]] Fees const&
    fees() const override
    {
        return base_.fees();
    }

    [[nodiscard]] Rules const&
    rules() const override
    {
        return base_.rules();
    }

    [[nodiscard]] bool
    exists(Keylet const& k) const override
    {
        if (wave_.keyIndex.contains(k.key))
            return read(k) != nullptr;
        return base_.exists(k);
    }

    [[nodiscard]] std::optional<key_type>
    succ(key_type const& key, std::optional<key_type> const& last) const override
    {
        return base_.succ(key, last);
    }

    [[nodiscard]] SLE::const_pointer
    read(Keylet const& k) const override
    {
        auto const it = wave_.keyIndex.find(k.key);
        if (it == wave_.keyIndex.end())
            return base_.read(k);
        auto const& sle = sles_[it->second];
        if (!sle || !k.check(*sle))
            return nullptr;
        return sle;
    }

    [[nodiscard]] STAmount
    balanceHookIOU(AccountID const& account, AccountID const& issuer, STAmount const& amount)
        const override
    {
        return base_.balanceHookIOU(account, issuer, amount);
    }

    [[nodiscard]] STAmount
    balanceHookMPT(AccountID const& account, MPTIssue const& issue, std::int64_t amount)
        const override
    {
        return base_.balanceHookMPT(account, issue, amount);
    }

    [[nodiscard]] STAmount
    balanceHookSelfIssueMPT(MPTIssue const& issue, std::int64_t amount) const override
    {
        return base_.balanceHookSelfIssueMPT(issue, amount);
    }

    [[nodiscard]] OwnerCounts
    ownerCountHook(AccountID const& account, OwnerCounts const& count) const override
    {
        return base_.ownerCountHook(account, count);
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesBegin() const override
    {
        return base_.slesBegin();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesEnd() const override
    {
        return base_.slesEnd();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesUpperBound(key_type const& key) const override
    {
        return base_.slesUpperBound(key);
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsBegin() const override
    {
        return base_.txsBegin();
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsEnd() const override
    {
        return base_.txsEnd();
    }

    [[nodiscard]] bool
    txExists(key_type const& key) const override
    {
        return base_.txExists(key);
    }

    [[nodiscard]] TxType
    txRead(key_type const& key) const override
    {
        return base_.txRead(key);
    }

    void
    forEachTx(std::function<void(STTx const&)> const& f, ParsedTxs const* parsed) const override
    {
        base_.forEachTx(f, parsed);
    }

private:
    ReadView const& base_;
    ScheduleWave const& wave_;
    std::vector<SLE::const_pointer> sles_;
};

// One group applied in isolation: its view over the closed snapshot (holding
// the not-yet-merged write-set) and the outcome of each of its transactions.
struct GroupResult
{
    OpenView view;
    std::vector<ApplyTransactionResult> outcomes;
};

// The views of one wave: the groups' views and the declared-entry view they read, the groups
// destroyed first.
struct WaveViews
{
    std::unique_ptr<DeclaredReadView> declared;
    std::vector<std::unique_ptr<GroupResult>> groups;
};

// The views of one scheduled pass: the view holding the earlier waves' writes, when there is more
// than one wave, and each wave's views, destroyed before it.
struct PassViews
{
    std::unique_ptr<OpenView> stage;
    std::vector<WaveViews> waves;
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
// transaction's metadata to carry its TransactionIndex from `indices`; an open
// view's transactions carry no metadata and pass unchanged.
class IndexingTxsView final : public TxsRawView
{
public:
    IndexingTxsView(
        TxsRawView& to,
        std::unordered_map<uint256, std::uint32_t, beast::Uhash<>> const& indices,
        bool open)
        : to_(to), indices_(indices), open_(open)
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
            it != indices_.end() && (metaData || open_),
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
    bool open_;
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
    std::vector<std::shared_ptr<STTx const>> serialOrder(sched.size());
    for (auto const& group : sched.groups)
    {
        for (std::size_t k = 0; k < group.positions.size(); ++k)
            serialOrder[group.positions[k]] = group.txns[k];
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

    // Applies an input holding a Batch serially; groups cannot index its inner transactions.
    if (std::ranges::any_of(
            serialOrder, [](auto const& tx) { return tx->getTxnType() == ttBATCH; }))
    {
        JLOG(j.debug()) << "applySchedule: the input holds a Batch; applying serially";
        return applySerially();
    }

    res.groupCount = sched.groups.size();
    auto const firstIndex = static_cast<std::uint32_t>(OpenView(&closed).txCount());

    // With more than one wave, each wave reads `closed` with the earlier waves' writes, which
    // `views.stage` collects until the last wave is done.
    PassViews views;
    if (sched.waves.size() > 1)
        views.stage = std::make_unique<OpenView>(&closed);
    views.waves.reserve(sched.waves.size());
    std::unordered_map<uint256, std::uint32_t, beast::Uhash<>> indices;
    for (auto const& wave : sched.waves)
    {
        ReadView const& base = views.stage ? *views.stage : closed;

        // Read every declared entry once, so the groups read them without the base's locks.
        auto stepStart = std::chrono::steady_clock::now();
        auto declared = std::make_unique<DeclaredReadView>(base, wave);
        auto const keyCount = wave.keys.size();
        runOnThreads((keyCount + kFillChunk - 1) / kFillChunk, workers, [&](std::size_t chunk) {
            declared->fill(chunk * kFillChunk, std::min(keyCount, (chunk + 1) * kFillChunk));
        });
        res.fillUs += perf::elapsedUs(stepStart);

        // Apply each group in isolation. Results go into index-keyed slots so the
        // merge below follows the deterministic group order, not completion order.
        stepStart = std::chrono::steady_clock::now();
        std::vector<std::unique_ptr<GroupResult>> slots(wave.endGroup - wave.firstGroup);
        runOnThreads(slots.size(), workers, [&](std::size_t i) {
            slots[i] = std::make_unique<GroupResult>(applyGroupIsolated(
                registry, *declared, sched.groups[wave.firstGroup + i].txns, retryAssured, j));
        });
        res.groupsUs += perf::elapsedUs(stepStart);

        stepStart = std::chrono::steady_clock::now();
        if (writeSetsOverlap(slots))
        {
            JLOG(j.warn())
                << "applySchedule: groups wrote the same ledger entry; applying serially";
            return applySerially();
        }
        res.overlapUs += perf::elapsedUs(stepStart);

        stepStart = std::chrono::steady_clock::now();
        for (std::size_t g = 0; g < slots.size(); ++g)
        {
            auto const& positions = sched.groups[wave.firstGroup + g].positions;
            auto const& outcomes = slots[g]->outcomes;
            for (std::size_t k = 0; k < positions.size(); ++k)
                res.outcomes[positions[k]] = outcomes[k];
        }

        // A serial pass gives each applied transaction the next TransactionIndex,
        // so its index is its rank, in input order, among those that applied.
        for (auto pos = wave.firstPosition; pos < wave.endPosition; ++pos)
        {
            if (res.outcomes[pos] == ApplyTransactionResult::Success)
            {
                indices.emplace(
                    serialOrder[pos]->getTransactionID(),
                    firstIndex + static_cast<std::uint32_t>(res.applied++));
            }
        }

        // Merge the disjoint write-sets in fixed group order.
        IndexingTxsView target(views.stage ? *views.stage : to, indices, closed.open());
        for (auto const& slot : slots)
            slot->view.apply(target);
        res.mergeUs += perf::elapsedUs(stepStart);

        views.waves.push_back(
            WaveViews{.declared = std::move(declared), .groups = std::move(slots)});
    }

    if (views.stage)
    {
        auto const stepStart = std::chrono::steady_clock::now();
        views.stage->apply(to);
        res.mergeUs += perf::elapsedUs(stepStart);
    }

    res.views = std::make_shared<PassViews>(std::move(views));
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

}  // namespace xrpl
