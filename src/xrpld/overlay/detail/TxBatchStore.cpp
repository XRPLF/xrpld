#include <xrpld/overlay/TxBatchStore.h>

#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace xrpl {

namespace {

// An acknowledgement never followed by its batch is forgotten after this long.
constexpr std::chrono::seconds kUnheldLifetime{60};

}  // namespace

uint256
txBatchDigest(
    PublicKey const& author,
    std::uint64_t seq,
    LedgerIndex ledgerSeq,
    std::span<uint256 const> txIds)
{
    Serializer s(4 + author.size() + 8 + 4 + (txIds.size() * uint256::size()));
    s.add32(HashPrefix::TxBatch);
    s.addRaw(author.slice());
    s.add64(seq);
    s.add32(ledgerSeq);
    for (auto const& id : txIds)
        s.addBitString(id);
    return s.getSHA512Half();
}

uint256
txBatchAckDigest(uint256 const& batchDigest, LedgerIndex ledgerSeq)
{
    return sha512Half(HashPrefix::TxBatchAck, batchDigest, ledgerSeq);
}

TxBatchStore::TxBatchStore(std::size_t certifyAcks, std::size_t maxPositionTxs)
    : certifyAcks_(certifyAcks), maxPositionTxs_(maxPositionTxs)
{
}

void
TxBatchStore::setCertifyAcks(std::size_t certifyAcks)
{
    std::scoped_lock const lock(mutex_);
    certifyAcks_ = certifyAcks;
    ++generation_;
}

std::size_t
TxBatchStore::certifyAcks() const
{
    std::scoped_lock const lock(mutex_);
    return certifyAcks_;
}

std::size_t
TxBatchStore::maxPositionTxs() const
{
    return maxPositionTxs_;
}

TxBatchStore::Claim
TxBatchStore::claim(PublicKey const& authorMaster, std::uint64_t seq, uint256 const& digest)
{
    std::scoped_lock const lock(mutex_);
    auto const [it, inserted] = claims_.try_emplace({authorMaster, seq}, digest);
    if (inserted)
        return Claim::New;
    return it->second == digest ? Claim::Same : Claim::Equivocation;
}

bool
TxBatchStore::certifiedLocked(Entry const& e) const
{
    return e.certified || e.acks.size() >= certifyAcks_;
}

TxBatchStore::Added
TxBatchStore::add(std::shared_ptr<TxBatch const> batch, Clock::time_point now)
{
    std::scoped_lock const lock(mutex_);
    if (batch->ledgerSeq + kTxBatchHoldLedgers < lastBuilt_)
        return Added::Stale;
    auto& e = entries_[batch->digest];
    if (e.batch)
        return Added::Duplicate;
    if (e.acks.empty() && e.sources.empty())
        e.created = now;
    for (auto const& tx : batch->txs)
        txBatches_[tx->getTransactionID()].push_back(batch->digest);
    e.batch = std::move(batch);
    ++generation_;
    return Added::New;
}

bool
TxBatchStore::addAckLocked(
    Entry& e,
    PublicKey const& validator,
    std::optional<PeerId> from,
    LedgerIndex sealedIn) const
{
    if (from && std::ranges::find(e.sources, *from) == e.sources.end())
        e.sources.push_back(*from);
    if (!e.sealedIn)
        e.sealedIn = sealedIn;
    if (!e.acks.insert(validator).second || e.certified)
        return false;
    e.certified = e.acks.size() >= certifyAcks_;
    return e.certified;
}

bool
TxBatchStore::addAck(
    uint256 const& digest,
    PublicKey const& validator,
    std::optional<PeerId> from,
    Clock::time_point now,
    LedgerIndex sealedIn)
{
    std::scoped_lock const lock(mutex_);
    auto [it, inserted] = entries_.try_emplace(digest);
    if (inserted)
        it->second.created = now;
    bool const certified = addAckLocked(it->second, validator, from, sealedIn);
    if (certified)
        ++generation_;
    return certified;
}

bool
TxBatchStore::arrived(
    uint256 const& digest,
    PublicKey const& author,
    PeerId from,
    Clock::time_point now,
    LedgerIndex sealedIn)
{
    std::scoped_lock const lock(mutex_);
    auto [it, inserted] = entries_.try_emplace(digest);
    auto& e = it->second;
    if (inserted)
        e.created = now;
    e.checking = true;
    // The author's signature over the digest covers its sealing ledger.
    e.sealedIn = sealedIn;
    bool const certified = addAckLocked(e, author, from, sealedIn);
    if (certified)
        ++generation_;
    return certified;
}

bool
TxBatchStore::held(uint256 const& digest) const
{
    std::scoped_lock const lock(mutex_);
    auto const it = entries_.find(digest);
    return it != entries_.end() && it->second.batch;
}

bool
TxBatchStore::certified(uint256 const& digest) const
{
    std::scoped_lock const lock(mutex_);
    auto const it = entries_.find(digest);
    return it != entries_.end() && certifiedLocked(it->second);
}

std::shared_ptr<TxBatch const>
TxBatchStore::get(uint256 const& digest) const
{
    std::scoped_lock const lock(mutex_);
    auto const it = entries_.find(digest);
    return it == entries_.end() ? nullptr : it->second.batch;
}

void
TxBatchStore::reject(uint256 const& digest, Clock::time_point now)
{
    std::scoped_lock const lock(mutex_);
    auto [it, inserted] = entries_.try_emplace(digest);
    if (inserted)
        it->second.created = now;
    it->second.rejected = true;
}

std::vector<std::pair<uint256, std::vector<TxBatchStore::PeerId>>>
TxBatchStore::toFetch(Clock::time_point now, Clock::duration retry)
{
    std::vector<std::pair<uint256, std::vector<PeerId>>> out;
    std::scoped_lock const lock(mutex_);
    for (auto& [digest, e] : entries_)
    {
        if (e.batch || e.rejected || e.checking || e.sources.empty() || !certifiedLocked(e))
            continue;
        if (e.asked && now - *e.asked < retry)
            continue;
        e.asked = now;
        out.emplace_back(digest, e.sources);
    }
    return out;
}

bool
TxBatchStore::ask(uint256 const& digest, Clock::time_point now, Clock::duration retry)
{
    std::scoped_lock const lock(mutex_);
    auto const it = entries_.find(digest);
    if (it == entries_.end())
        return false;
    auto& e = it->second;
    if (e.batch || e.rejected || e.checking || !certifiedLocked(e) ||
        (e.asked && now - *e.asked < retry))
        return false;
    e.asked = now;
    return true;
}

bool
TxBatchStore::requested(uint256 const& digest) const
{
    std::scoped_lock const lock(mutex_);
    auto const it = entries_.find(digest);
    return it != entries_.end() && !it->second.batch && it->second.asked.has_value();
}

std::vector<std::shared_ptr<TxBatch const>>
TxBatchStore::uncertified(PublicKey const& author, Clock::time_point now, Clock::duration retry)
{
    std::vector<std::shared_ptr<TxBatch const>> out;
    std::scoped_lock const lock(mutex_);
    for (auto& [_, e] : entries_)
    {
        if (!e.batch || e.batch->author != author || certifiedLocked(e) ||
            now - e.asked.value_or(e.created) < retry)
            continue;
        e.asked = now;
        out.push_back(e.batch);
    }
    return out;
}

bool
TxBatchStore::positionCandidateLocked(Entry const& e, LedgerIndex closingSeq) const
{
    if (!e.batch || e.batch->ledgerSeq >= closingSeq || !certifiedLocked(e))
        return false;
    return std::ranges::any_of(e.batch->txs, [&](auto const& tx) {
        auto const& id = tx->getTransactionID();
        return !e.batch->excluded.contains(id) && !resolved_.contains(id);
    });
}

TxBatchStore::Selection const&
TxBatchStore::selectionLocked(LedgerIndex closingSeq) const
{
    if (selection_ && selection_->closingSeq == closingSeq && selection_->generation == generation_)
        return *selection_;

    std::vector<std::pair<LedgerIndex, uint256>> candidates;
    for (auto const& [digest, e] : entries_)
    {
        if (positionCandidateLocked(e, closingSeq))
            candidates.emplace_back(e.batch->ledgerSeq, digest);
    }
    std::ranges::sort(candidates);

    // A prefix of one total order, so validators holding the same batches cut at the same one.
    Selection out;
    out.closingSeq = closingSeq;
    out.generation = generation_;
    HashSet<uint256> counted;
    for (auto const& [_, digest] : candidates)
    {
        auto const& batch = *entries_.at(digest).batch;
        for (auto const& tx : batch.txs)
        {
            auto const& id = tx->getTransactionID();
            if (!batch.excluded.contains(id) && !resolved_.contains(id))
                counted.insert(id);
        }
        if (counted.size() > maxPositionTxs_)
            break;
        out.batches.push_back(digest);
        out.chosen.insert(digest);
    }
    out.skipped = candidates.size() - out.batches.size();
    selection_ = std::move(out);
    return *selection_;
}

void
TxBatchStore::forEachPositionTx(
    LedgerIndex closingSeq,
    std::function<void(std::shared_ptr<STTx const> const&)> const& f) const
{
    HashSet<uint256> seen;
    std::scoped_lock const lock(mutex_);
    if (maxPositionTxs_ != 0)
    {
        // The capped selection, in its order.
        for (auto const& digest : selectionLocked(closingSeq).batches)
        {
            auto const& batch = *entries_.at(digest).batch;
            for (auto const& tx : batch.txs)
            {
                auto const& id = tx->getTransactionID();
                if (!batch.excluded.contains(id) && !resolved_.contains(id) &&
                    seen.insert(id).second)
                    f(tx);
            }
        }
        return;
    }
    for (auto const& [_, e] : entries_)
    {
        if (!e.batch || e.batch->ledgerSeq >= closingSeq || !certifiedLocked(e))
            continue;
        for (auto const& tx : e.batch->txs)
        {
            auto const& id = tx->getTransactionID();
            if (!e.batch->excluded.contains(id) && !resolved_.contains(id) &&
                seen.insert(id).second)
                f(tx);
        }
    }
}

bool
TxBatchStore::positionTx(uint256 const& txId, LedgerIndex closingSeq) const
{
    std::scoped_lock const lock(mutex_);
    auto const digests = txBatches_.find(txId);
    if (digests == txBatches_.end() || resolved_.contains(txId))
        return false;
    if (maxPositionTxs_ != 0)
    {
        // Only a batch of the capped selection puts a transaction in the position.
        auto const& chosen = selectionLocked(closingSeq).chosen;
        return std::ranges::any_of(digests->second, [&](uint256 const& digest) {
            return chosen.contains(digest) && !entries_.at(digest).batch->excluded.contains(txId);
        });
    }
    return std::ranges::any_of(digests->second, [&](uint256 const& digest) {
        auto const it = entries_.find(digest);
        if (it == entries_.end())
            return false;
        auto const& e = it->second;
        return e.batch && e.batch->ledgerSeq < closingSeq && certifiedLocked(e) &&
            !e.batch->excluded.contains(txId);
    });
}

TxBatchStore::PositionBatches
TxBatchStore::positionBatches(LedgerIndex closingSeq) const
{
    std::scoped_lock const lock(mutex_);
    if (maxPositionTxs_ != 0)
    {
        auto const& selection = selectionLocked(closingSeq);
        return {.selected = selection.batches.size(), .skipped = selection.skipped};
    }
    auto const selected = std::ranges::count_if(
        entries_, [&](auto const& kv) { return positionCandidateLocked(kv.second, closingSeq); });
    return {.selected = static_cast<std::size_t>(selected), .skipped = 0};
}

std::size_t
TxBatchStore::unheld(LedgerIndex closingSeq) const
{
    std::size_t out = 0;
    std::scoped_lock const lock(mutex_);
    for (auto const& [_, e] : entries_)
    {
        // A batch sealed too long ago would be rejected as stale on arrival.
        if (e.batch || e.rejected || !e.sealedIn || *e.sealedIn >= closingSeq ||
            *e.sealedIn + kTxBatchHoldLedgers < lastBuilt_ || !certifiedLocked(e))
            continue;
        ++out;
    }
    return out;
}

bool
TxBatchStore::pending(uint256 const& txId) const
{
    std::scoped_lock const lock(mutex_);
    auto const digests = txBatches_.find(txId);
    if (digests == txBatches_.end() || resolved_.contains(txId))
        return false;
    // Only a certified batch holds a transaction back.
    return std::ranges::any_of(digests->second, [&](uint256 const& digest) {
        auto const it = entries_.find(digest);
        return it != entries_.end() && certifiedLocked(it->second);
    });
}

void
TxBatchStore::resolve(LedgerIndex builtSeq, std::span<uint256 const> txIds, Clock::time_point now)
{
    std::scoped_lock const lock(mutex_);
    ++generation_;
    lastBuilt_ = std::max(lastBuilt_, builtSeq);
    for (auto const& id : txIds)
        resolved_[id] = builtSeq;

    for (auto it = entries_.begin(); it != entries_.end();)
    {
        auto const& e = it->second;
        bool const old = e.batch ? e.batch->ledgerSeq + kTxBatchHoldLedgers < lastBuilt_
                                 : now - e.created > kUnheldLifetime;
        if (!old)
        {
            ++it;
            continue;
        }
        if (e.batch)
        {
            for (auto const& tx : e.batch->txs)
            {
                auto const ref = txBatches_.find(tx->getTransactionID());
                if (ref == txBatches_.end())
                    continue;
                std::erase(ref->second, it->first);
                if (ref->second.empty())
                    txBatches_.erase(ref);
            }
        }
        it = entries_.erase(it);
    }

    // Claims and resolutions go with the batches that needed them.
    std::erase_if(claims_, [this](auto const& c) { return !entries_.contains(c.second); });
    std::erase_if(resolved_, [this](auto const& r) {
        return r.second + kTxBatchHoldLedgers < lastBuilt_ && !txBatches_.contains(r.first);
    });
}

std::size_t
TxBatchStore::heldCount() const
{
    std::scoped_lock const lock(mutex_);
    std::size_t n = 0;
    for (auto const& [_, e] : entries_)
    {
        if (e.batch)
            ++n;
    }
    return n;
}

void
TxBatchStore::findTxs(std::span<uint256 const> txIds, ParsedTxs& parsed) const
{
    HashSet<uint256> wanted;
    for (auto const& id : txIds)
    {
        if (!parsed.contains(id))
            wanted.insert(id);
    }
    if (wanted.empty())
        return;

    std::scoped_lock const lock(mutex_);
    // Only the held batches that carry a wanted transaction are scanned.
    HashSet<uint256> digests;
    for (auto const& id : wanted)
    {
        auto const refs = txBatches_.find(id);
        if (refs == txBatches_.end())
            continue;
        for (auto const& digest : refs->second)
        {
            auto const e = entries_.find(digest);
            if (e != entries_.end() && e->second.batch)
            {
                digests.insert(digest);
                break;
            }
        }
    }
    for (auto const& digest : digests)
    {
        for (auto const& tx : entries_.at(digest).batch->txs)
        {
            auto const& id = tx->getTransactionID();
            if (wanted.erase(id) != 0)
                parsed.emplace(id, tx);
        }
    }
}

}  // namespace xrpl
