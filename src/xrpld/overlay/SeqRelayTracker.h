#pragma once

#include <xrpld/overlay/CheckWithoutApply.h>
#include <xrpld/overlay/Peer.h>

#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/hash_append.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/Units.h>

#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <vector>

namespace xrpl {

/**
 * The first transaction relayed or admitted for each account and SeqProxy by a node that checks
 * transactions with checkWithoutApply instead of applying them to its open ledger. A different
 * transaction for the same account and SeqProxy passes only at a fee level more than
 * `retryPercent` percent above the recorded one, which it then replaces, as TxQ replaces a queued
 * transaction at `retry_sequence_percent`.
 *
 * An account's Sequence entries below its Sequence in the last closed ledger are dropped when the
 * account is next consulted, and every entry is dropped kMaxAge ledgers after it was recorded. At
 * most `maxEntries` are held; the least recently recorded entry is evicted first. Thread-safe.
 */
class SeqRelayTracker
{
public:
    // Most entries held at once.
    static constexpr std::size_t kMaxEntries = 200'000;
    // Ledgers an entry is held after it was recorded.
    static constexpr LedgerIndex kMaxAge = 8;
    // Most peers an entry remembers as having had a transaction refused for it.
    static constexpr std::size_t kMaxRefusedPeers = 16;

    enum class Verdict : std::uint8_t {
        // Relay or admit the transaction.
        Pass,
        // Drop the transaction.
        Refuse,
        // Drop the transaction and charge the peer that sent it.
        Charge,
    };

    /**
     * @param retryPercent How many percent above the recorded fee level a replacement's fee
     *        level must exceed.
     * @param maxEntries Most entries held at once; at least one.
     */
    explicit SeqRelayTracker(std::uint32_t retryPercent, std::size_t maxEntries = kMaxEntries);

    /**
     * Consult the entry for `account` and `seq` about transaction `id`, which passed
     * checkWithoutApply with `checked`; records it when it passes.
     *
     * @param from The peer that relayed it, or none for a client submit.
     * @return Pass for the recorded transaction, the first for its key, or a replacement at a
     *         high enough fee level; otherwise Refuse, or Charge when `from` already had a
     *         transaction refused for this key.
     */
    Verdict
    admit(
        AccountID const& account,
        SeqProxy seq,
        uint256 const& id,
        CheckedTx const& checked,
        std::optional<Peer::ID> from);

    /**
     * Ledger `seq` was published; drops the entries recorded kMaxAge or more ledgers before it.
     */
    void
    onLedger(LedgerIndex seq);

    /**
     * @return The number of entries held.
     */
    [[nodiscard]] std::size_t
    size() const;

    /**
     * @return The number of entries held for `account`.
     */
    [[nodiscard]] std::size_t
    size(AccountID const& account) const;

    /**
     * @return The transaction recorded for `account` and `seq`, if any.
     */
    [[nodiscard]] std::optional<uint256>
    recorded(AccountID const& account, SeqProxy seq) const;

private:
    struct Key
    {
        AccountID account;
        SeqProxy seq;

        friend bool
        operator==(Key const&, Key const&) = default;

        template <class Hasher>
        friend void
        hash_append(Hasher& h, Key const& k) noexcept
        {
            using beast::hash_append;
            hash_append(h, k.account, k.seq.value(), k.seq.isTicket());
        }
    };

    struct Entry
    {
        Key key;
        uint256 id;
        FeeLevel64 feeLevel;
        // The last ledger published when it was recorded.
        LedgerIndex ledgerSeq;
        std::vector<Peer::ID> refused;
    };

    using List = std::list<Entry>;

    // Removes the entry at `it` from every index; mutex_ held.
    void
    erase(List::iterator it);

    // Drops the Sequence entries of `account` below `accountSeq`; mutex_ held.
    void
    dropPassed(AccountID const& account, std::uint32_t accountSeq);

    std::uint32_t const retryPercent_;
    std::size_t const maxEntries_;
    mutable std::mutex mutex_;
    // The last ledger published.
    LedgerIndex ledger_ = 0;
    // Least recently recorded first.
    List lru_;
    HardenedHashMap<Key, List::iterator> index_;
    // Each account's entries, for dropping those its Sequence passed.
    HardenedHashMap<AccountID, std::vector<List::iterator>> accounts_;
};

}  // namespace xrpl
