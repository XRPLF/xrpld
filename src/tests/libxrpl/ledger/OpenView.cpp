// OpenView's state and transaction tables against a std::map model: every read,
// succ, iteration and the exact sequence apply() emits, including on copies
// taken along the way. A benchmark of the per-batch open-ledger copy follows.

#include <xrpl/ledger/OpenView.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/RawView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/tx/apply.h>

#include <gtest/gtest.h>
#include <helpers/Account.h>
#include <helpers/TxTest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <ratio>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

enum class Act : char { Insert = 'i', Replace = 'r', Erase = 'e' };

// Records what OpenView::apply() hands to its target, in order.
class Recorder : public TxsRawView
{
public:
    XRPAmount destroyed{0};
    std::vector<std::pair<Act, uint256>> items;
    std::vector<uint256> txs;

    void
    rawErase(SLE::Ref sle) override
    {
        items.emplace_back(Act::Erase, sle->key());
    }

    void
    rawInsert(SLE::Ref sle) override
    {
        items.emplace_back(Act::Insert, sle->key());
    }

    void
    rawReplace(SLE::Ref sle) override
    {
        items.emplace_back(Act::Replace, sle->key());
    }

    void
    rawDestroyXRP(XRPAmount const& fee) override
    {
        destroyed += fee;
    }

    void
    rawTxInsert(
        ReadView::key_type const& key,
        std::shared_ptr<Serializer const> const&,
        std::shared_ptr<Serializer const> const&) override
    {
        txs.push_back(key);
    }
};

// The state the view shows, the actions it holds, and its tx keys.
struct Model
{
    std::map<uint256, Blob> state;
    std::map<uint256, Act> actions;
    std::map<uint256, int> txs;
    XRPAmount destroyed{0};

    void
    insert(uint256 const& key, Blob blob)
    {
        state[key] = std::move(blob);
        auto const it = actions.find(key);
        if (it == actions.end())
        {
            actions.emplace(key, Act::Insert);
        }
        else
        {
            it->second = Act::Replace;  // only Erase can precede an insert
        }
    }

    void
    replace(uint256 const& key, Blob blob)
    {
        state[key] = std::move(blob);
        actions.try_emplace(key, Act::Replace);
    }

    void
    erase(uint256 const& key)
    {
        state.erase(key);
        auto const it = actions.find(key);
        if (it == actions.end())
        {
            actions.emplace(key, Act::Erase);
        }
        else if (it->second == Act::Insert)
        {
            actions.erase(it);
        }
        else
        {
            it->second = Act::Erase;
        }
    }
};

Blob
bytes(SLE const& sle)
{
    Serializer s;
    sle.add(s);
    return s.peekData();
}

uint256
randomKey(beast::XorShiftEngine& rng)
{
    uint256 key;
    for (auto& byte : key)
        byte = static_cast<std::uint8_t>(rng());
    // Half the keys crowd a few shards; some sit on a shard's first or last key.
    if ((rng() % 2) != 0u)
        key.data()[0] = static_cast<std::uint8_t>((rng() % 4) * 0x40);
    if ((rng() % 8) == 0u)
    {
        auto const fill = (rng() % 2) != 0u ? 0xff : 0x00;
        std::fill(key.begin() + 2, key.end(), static_cast<std::uint8_t>(fill));
        key.data()[1] = (key.data()[1] & 0xf0) | (fill & 0x0f);
    }
    // Ledgers reject the zero key.
    if (key.isZero())
        key.data()[uint256::size() - 1] = 1;
    return key;
}

std::shared_ptr<SLE>
makeEntry(uint256 const& key, std::uint32_t flags)
{
    auto sle = std::make_shared<SLE>(ltACCOUNT_ROOT, key);
    sle->setFieldU32(sfFlags, flags);
    return sle;
}

void
expectMatches(OpenView const& view, Model const& model)
{
    std::vector<uint256> seen;
    for (auto const& sle : view.sles)
    {
        seen.push_back(sle->key());
        auto const it = model.state.find(sle->key());
        ASSERT_NE(it, model.state.end());
        EXPECT_EQ(bytes(*sle), it->second);
    }
    std::vector<uint256> expected;
    expected.reserve(model.state.size());
    for (auto const& [key, blob] : model.state)
        expected.push_back(key);
    EXPECT_EQ(seen, expected);

    Recorder recorder;
    view.apply(recorder);
    EXPECT_EQ(recorder.destroyed, model.destroyed);
    std::vector<std::pair<Act, uint256>> expectedItems;
    expectedItems.reserve(model.actions.size());
    for (auto const& [key, act] : model.actions)
        expectedItems.emplace_back(act, key);
    EXPECT_EQ(recorder.items, expectedItems);
    std::vector<uint256> expectedTxs;
    expectedTxs.reserve(model.txs.size());
    for (auto const& [key, n] : model.txs)
        expectedTxs.push_back(key);
    EXPECT_EQ(recorder.txs, expectedTxs);
    EXPECT_EQ(view.txCount(), model.txs.size());
}

std::optional<uint256>
modelSucc(Model const& model, uint256 const& key, std::optional<uint256> const& last)
{
    auto const it = model.state.upper_bound(key);
    if (it == model.state.end() || (last && it->first >= *last))
        return std::nullopt;
    return it->first;
}

std::shared_ptr<STTx const>
payment(Account const& from, Account const& to, std::uint32_t seq)
{
    return transactions::PaymentBuilder{from, to, XRP(1)}
        .setSequence(seq)
        .setFee(XRPAmount{10})
        .build(from.pk(), from.sk())
        .getSTTx();
}

}  // namespace

TEST(OpenView, random_raw_writes_match_a_model)
{
    TxTest const env;
    auto const& closed = *env.getClosedLedgerPtr();
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto base = std::make_shared<Ledger>(closed, closeTime);

    beast::XorShiftEngine rng{25};
    Model model;
    std::vector<uint256> ours;  // keys this test created, present or not
    for (int i = 0; i < 1500; ++i)
    {
        auto const key = randomKey(rng);
        if (base->exists(Keylet(ltACCOUNT_ROOT, key)))
            continue;
        base->rawInsert(makeEntry(key, i));
        ours.push_back(key);
    }
    for (auto const& sle : base->sles)
        model.state[sle->key()] = bytes(*sle);

    auto txn = std::make_shared<Serializer>();
    payment(Account("alice"), Account("bob"), 1)->add(*txn);
    auto const meta = txn;

    OpenView view(&*base);
    std::vector<std::pair<std::unique_ptr<OpenView>, Model>> copies;

    for (int step = 0; step < 12000; ++step)
    {
        auto const pick = ours[rng() % ours.size()];
        auto const present = model.state.contains(pick);
        switch (rng() % 8)
        {
            case 0: {
                auto const key = randomKey(rng);
                if (model.state.contains(key))
                    break;
                auto const sle = makeEntry(key, step);
                view.rawInsert(sle);
                model.insert(key, bytes(*sle));
                ours.push_back(key);
                break;
            }
            case 1:
                if (!present)
                {
                    // Re-insert a key erased earlier (Erase becomes Replace).
                    auto const sle = makeEntry(pick, step);
                    view.rawInsert(sle);
                    model.insert(pick, bytes(*sle));
                }
                break;
            case 2:
            case 3:
                if (present)
                {
                    auto const sle =
                        std::make_shared<SLE>(*view.read(Keylet(ltACCOUNT_ROOT, pick)));
                    sle->setFieldU32(sfFlags, step);
                    view.rawReplace(sle);
                    model.replace(pick, bytes(*sle));
                }
                break;
            case 4:
                if (present)
                {
                    auto const sle =
                        std::make_shared<SLE>(*view.read(Keylet(ltACCOUNT_ROOT, pick)));
                    view.rawErase(sle);
                    model.erase(pick);
                }
                break;
            case 5: {
                auto const key = randomKey(rng);
                if (model.txs.contains(key))
                    break;
                view.rawTxInsert(key, txn, meta);
                model.txs.emplace(key, step);
                break;
            }
            case 6: {
                XRPAmount const fee{static_cast<std::int64_t>(rng() % 100)};
                view.rawDestroyXRP(fee);
                model.destroyed += fee;
                break;
            }
            default:
                if (rng() % 40 == 0)
                    copies.emplace_back(std::make_unique<OpenView>(view), model);
                break;
        }

        auto const probe = (rng() % 2) != 0u ? randomKey(rng) : ours[rng() % ours.size()];
        auto const sle = view.read(Keylet(ltACCOUNT_ROOT, probe));
        auto const it = model.state.find(probe);
        ASSERT_EQ(sle != nullptr, it != model.state.end());
        if (sle)
        {
            EXPECT_EQ(bytes(*sle), it->second);
        }
        EXPECT_EQ(view.exists(Keylet(ltACCOUNT_ROOT, probe)), it != model.state.end());
        EXPECT_EQ(view.succ(probe), modelSucc(model, probe, std::nullopt));
        auto const last = randomKey(rng);
        EXPECT_EQ(view.succ(probe, last), modelSucc(model, probe, last));
        EXPECT_EQ(view.txExists(probe), model.txs.contains(probe));

        auto const upper = view.sles.upperBound(probe);
        auto const modelUpper = model.state.upper_bound(probe);
        ASSERT_EQ(upper == view.sles.end(), modelUpper == model.state.end());
        if (modelUpper != model.state.end())
        {
            EXPECT_EQ((*upper)->key(), modelUpper->first);
        }

        if (step % 2000 == 0)
            expectMatches(view, model);
    }

    expectMatches(view, model);
    for (auto const& [copy, copyModel] : copies)
        expectMatches(*copy, copyModel);

    // Applied to the ledger, the state is exactly the model's.
    copies.clear();
    view.apply(*base);
    std::map<uint256, Blob> applied;
    for (auto const& sle : base->sles)
        applied[sle->key()] = bytes(*sle);
    EXPECT_EQ(applied, model.state);
}

// A view applied to a ledger by root branch on several threads leaves the ledger's maps as
// applying it through the RawView calls one by one does.
TEST(OpenView, apply_by_branch_matches_apply)
{
    TxTest const env;
    auto const& closed = *env.getClosedLedgerPtr();
    auto const closeTime = env.getCloseTime() + closed.header().closeTimeResolution;
    auto base = std::make_shared<Ledger>(closed, closeTime);
    beast::XorShiftEngine rng{26};
    std::vector<uint256> ours;
    for (int i = 0; i < 3000; ++i)
    {
        auto const key = randomKey(rng);
        if (base->exists(Keylet(ltACCOUNT_ROOT, key)))
            continue;
        base->rawInsert(makeEntry(key, i));
        ours.push_back(key);
    }
    base->stateMap().flushDirty(NodeObjectType::AccountNode);
    base->txMap().flushDirty(NodeObjectType::TransactionNode);
    base->unshare();
    ASSERT_TRUE(base->setAccepted(closeTime, closed.header().closeTimeResolution, true));

    auto txn = std::make_shared<Serializer>();
    payment(Account("alice"), Account("bob"), 1)->add(*txn);

    for (unsigned const workers : {1u, 2u, 8u})
    {
        OpenView view(&*base);
        std::set<uint256> touched;
        for (int step = 0; step < 4000; ++step)
        {
            auto const pick = ours[rng() % ours.size()];
            switch (rng() % 4)
            {
                case 0: {
                    auto const key = randomKey(rng);
                    if (view.exists(Keylet(ltACCOUNT_ROOT, key)))
                        break;
                    view.rawInsert(makeEntry(key, step));
                    break;
                }
                case 1:
                    if (!touched.insert(pick).second)
                        break;
                    if (auto const sle = view.read(Keylet(ltACCOUNT_ROOT, pick)))
                    {
                        auto const copy = std::make_shared<SLE>(*sle);
                        copy->setFieldU32(sfFlags, step);
                        view.rawReplace(copy);
                    }
                    break;
                case 2:
                    if (!touched.insert(pick).second)
                        break;
                    if (auto const sle = view.read(Keylet(ltACCOUNT_ROOT, pick)))
                        view.rawErase(std::make_shared<SLE>(*sle));
                    break;
                default: {
                    auto const key = randomKey(rng);
                    if (view.txExists(key))
                        break;
                    auto meta = std::make_shared<Serializer>();
                    meta->add32(static_cast<std::uint32_t>(step));
                    view.rawTxInsert(key, txn, meta);
                    break;
                }
            }
        }
        view.rawDestroyXRP(XRPAmount{123});

        Ledger inTurn(*base, closeTime + closed.header().closeTimeResolution);
        Ledger byBranch(*base, closeTime + closed.header().closeTimeResolution);
        TxsRawView& raw = inTurn;
        view.apply(raw);
        view.apply(byBranch, workers);
        EXPECT_EQ(byBranch.stateMap().getHash(), inTurn.stateMap().getHash());
        EXPECT_EQ(byBranch.txMap().getHash(), inTurn.txMap().getHash());
        EXPECT_EQ(byBranch.header().drops, inTurn.header().drops);
    }
}

// Copies an open view holding ~20,000 txs and ~40,000 state entries and applies
// a 50-payment batch to the copy, as OpenLedger::modify does, then frees the
// old view. Run explicitly:
//   xrpl_tests --gtest_filter='OpenView.copy_and_batch_benchmark'
// Debug numbers are directional only.
// Inserting a transaction records when; keepTxSeen only moves the time
// earlier; copies keep their own times; the visitors pass the time.
TEST(OpenView, tx_seen_times)
{
    using namespace std::chrono_literals;
    TxTest const env;
    auto const closed = env.getClosedLedgerPtr();
    OpenView view(kOpenLedger, closed->rules(), closed);
    auto const txn = std::make_shared<Serializer>();
    payment(Account("alice"), Account("bob"), 1)->add(*txn);
    uint256 const first{1};
    uint256 const second{2};
    uint256 const absent{3};

    auto const before = std::chrono::system_clock::now();
    view.rawTxInsert(first, txn, nullptr);
    view.rawTxInsert(second, txn, nullptr);
    auto const after = std::chrono::system_clock::now();

    ASSERT_TRUE(view.txSeen(first));
    EXPECT_GE(view.txSeen(first).value_or(TxSeenTime{}), before);
    EXPECT_LE(view.txSeen(first).value_or(TxSeenTime::max()), after);
    EXPECT_FALSE(view.txSeen(absent));

    auto const earlier = before - 10s;
    view.keepTxSeen(first, earlier);
    EXPECT_EQ(view.txSeen(first), earlier);
    view.keepTxSeen(first, after + 10s);
    EXPECT_EQ(view.txSeen(first), earlier);
    view.keepTxSeen(absent, earlier);
    EXPECT_FALSE(view.txExists(absent));
    EXPECT_EQ(view.txCount(), 2u);

    OpenView copy(view);
    copy.keepTxSeen(first, earlier - 10s);
    EXPECT_EQ(copy.txSeen(first), earlier - 10s);
    EXPECT_EQ(view.txSeen(first), earlier);

    std::map<uint256, TxSeenTime> visited;
    view.visitTxs([&](uint256 const& key, Slice, TxSeenTime seen) { visited[key] = seen; });
    EXPECT_EQ(visited.size(), 2u);
    EXPECT_EQ(visited[first], earlier);
    EXPECT_EQ(visited[second], view.txSeen(second).value_or(TxSeenTime{}));

    OpenView without(kOpenLedger, closed->rules(), closed);
    without.rawTxInsert(second, txn, nullptr);
    visited.clear();
    copy.visitTxsNotIn(
        without, [&](uint256 const& key, Slice, TxSeenTime seen) { visited[key] = seen; });
    EXPECT_EQ(visited.size(), 1u);
    EXPECT_EQ(visited[first], earlier - 10s);
}

// A relayed first-seen time counts back at most maxBack from arrival and
// never past it.
TEST(OpenView, first_seen_from_relay)
{
    using namespace std::chrono_literals;
    TxSeenTime const arrived = std::chrono::system_clock::now();
    EXPECT_EQ(firstSeenFromRelay(arrived, std::nullopt, 500ms), arrived);
    EXPECT_EQ(firstSeenFromRelay(arrived, arrived - 200ms, 500ms), arrived - 200ms);
    EXPECT_EQ(firstSeenFromRelay(arrived, arrived - 2s, 500ms), arrived - 500ms);
    EXPECT_EQ(firstSeenFromRelay(arrived, arrived + 1s, 500ms), arrived);

    // Peers relay milliseconds since the Unix epoch.
    auto const ms = txSeenMs(arrived);
    EXPECT_EQ(txSeenFromMs(ms), std::chrono::floor<std::chrono::milliseconds>(arrived));
    EXPECT_EQ(txSeenMs(txSeenFromMs(ms)), ms);
    // A time past what TxSeenTime holds is capped, then bounded by arrival.
    EXPECT_EQ(
        firstSeenFromRelay(arrived, txSeenFromMs(std::numeric_limits<std::uint64_t>::max()), 500ms),
        arrived);
}

TEST(OpenView, copy_and_batch_benchmark)
{
    constexpr int kSenders = 50;
    constexpr int kStateEntries = 40000;
    constexpr int kTxs = 20000;
    constexpr int kReps = 15;

    TxTest env;
    std::vector<Account> accounts;
    accounts.reserve(kSenders * 2);
    for (int i = 0; i < kSenders * 2; ++i)
        accounts.emplace_back("cow" + std::to_string(i));
    for (auto const& a : accounts)
        env.createAccount(a, XRP(10000));
    env.close();

    auto const closed = env.getClosedLedgerPtr();
    std::vector<std::uint32_t> seqs;
    seqs.reserve(kSenders);
    for (int i = 0; i < kSenders; ++i)
        seqs.push_back(env.getAccountRoot(accounts[i].id()).getSequence());

    auto current = std::make_shared<OpenView>(kOpenLedger, closed->rules(), closed);
    beast::XorShiftEngine rng{4096};
    auto txn = std::make_shared<Serializer>();
    payment(accounts[0], accounts[1], 1)->add(*txn);
    auto uniformKey = [&rng]() {
        uint256 key;
        for (auto& byte : key)
            byte = static_cast<std::uint8_t>(rng());
        return key;
    };
    for (int i = 0; i < kStateEntries; ++i)
        current->rawInsert(makeEntry(uniformKey(), i));
    for (int i = 0; i < kTxs; ++i)
        current->rawTxInsert(uniformKey(), txn, nullptr);

    auto const journal = env.getServiceRegistry().getJournal("bench");
    std::vector<double> copyUs;
    std::vector<double> applyUs;
    std::vector<double> freeUs;
    for (int rep = 0; rep < kReps; ++rep)
    {
        std::vector<std::shared_ptr<STTx const>> batch;
        batch.reserve(kSenders);
        for (int i = 0; i < kSenders; ++i)
            batch.push_back(payment(accounts[i], accounts[kSenders + i], seqs[i]++));

        auto const t0 = std::chrono::steady_clock::now();
        auto next = std::make_shared<OpenView>(*current);
        auto const t1 = std::chrono::steady_clock::now();
        for (auto const& tx : batch)
        {
            auto const result = apply(env.getServiceRegistry(), *next, *tx, TapNone, journal);
            EXPECT_TRUE(result.applied);
        }
        auto const t2 = std::chrono::steady_clock::now();
        auto previous = std::exchange(current, std::move(next));
        previous.reset();
        auto const t3 = std::chrono::steady_clock::now();

        using Us = std::chrono::duration<double, std::micro>;
        copyUs.push_back(Us(t1 - t0).count());
        applyUs.push_back(Us(t2 - t1).count());
        freeUs.push_back(Us(t3 - t2).count());
    }
    EXPECT_EQ(current->txCount(), static_cast<std::size_t>(kTxs + (kReps * kSenders)));

    auto median = [](std::vector<double> v) {
        std::ranges::sort(v);
        return v[v.size() / 2];
    };
    std::println(
        "\n=== OpenView copy + {}-tx batch: {} state entries, {} txs (median of {}) ===",
        kSenders,
        kStateEntries,
        kTxs,
        kReps);
    std::println(
        "  copy {:10.1f} us   apply {:10.1f} us   free {:10.1f} us",
        median(copyUs),
        median(applyUs),
        median(freeUs));
    std::println("(build type dominates these numbers; Debug is directional only)");
}

}  // namespace xrpl::test
