#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>

#include <xrpld/app/consensus/RCLConsensus.h>
#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/TxBatchStore.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/PerfLog.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol_autogen/transactions/Payment.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ostream>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * Times the steps of a validator's accept over a ledger of kPayments XRP
 * Payments to random recipients among kAccounts accounts, on a NuDB NodeStore,
 * after reading each sender and recipient through CachedSLEs as the open ledger
 * does: the canonical set from the consensus tx set and the batches holding
 * its transactions, buildLedger, TxQ::processClosedLedger and
 * LedgerMaster::storeLedger, with each serial step of the build timed on its
 * own. Manual suite;
 * run it by name:
 *   xrpld --unittest=BuildLedgerBench
 * Debug numbers are directional only; compare builds of the same type.
 */
class BuildLedgerBench_test : public beast::unit_test::Suite
{
    static constexpr std::size_t kPayments = 15'000;
    static constexpr std::size_t kAccounts = 100'000;
    static constexpr int kReps = 3;

    struct Rep
    {
        std::int64_t canonicalUs = 0;
        std::int64_t buildUs = 0;
        BuildLedgerTimes times;
        std::int64_t txqUs = 0;
        std::int64_t storeUs = 0;
        std::int64_t writeUs = 0;
        std::size_t written = 0;
        std::size_t txs = 0;
    };

    void
    print(char const* label, std::vector<Rep> const& reps)
    {
        auto best = [&](auto field) {
            std::int64_t b = -1;
            for (auto const& r : reps)
            {
                if (b < 0 || field(r) < b)
                    b = field(r);
            }
            return b / 1000.0;
        };
        log << label << " (best of " << reps.size() << ", ms): build "
            << best([](Rep const& r) { return r.buildUs; }) << " ("
            << best([](Rep const& r) { return r.buildUs; }) * 1000.0 / kPayments
            << " us/tx), apply "
            << best([](Rep const& r) { return r.buildUs - r.times.accumApplyUs - r.times.flushUs; })
            << ", accum_apply " << best([](Rep const& r) { return r.times.accumApplyUs; })
            << ", flush " << best([](Rep const& r) { return r.times.flushUs; }) << ", txq "
            << best([](Rep const& r) { return r.txqUs; }) << ", deferred write (off path) "
            << best([](Rep const& r) { return r.writeUs; }) << std::endl;
        auto const perTx = [&](auto field) { return best(field) * 1000.0 / kPayments; };
        log << label << " us/tx (best of " << reps.size() << "): pass0 "
            << perTx([](Rep const& r) { return r.times.pass0Us; }) << ", flush "
            << perTx([](Rep const& r) { return r.times.flushUs; }) << ", canonical "
            << perTx([](Rep const& r) { return r.canonicalUs; }) << ", txq "
            << perTx([](Rep const& r) { return r.txqUs; }) << ", accept "
            << perTx([](Rep const& r) { return r.canonicalUs + r.buildUs + r.txqUs; }) << std::endl;

        // The serial steps of the accept around the first pass's workers, each its best rep.
        struct Piece
        {
            char const* name;
            std::int64_t (*field)(Rep const&);
        };
        static constexpr Piece kPieces[] = {
            {.name = "schedule", .field = [](Rep const& r) { return r.times.scheduleUs; }},
            {.name = "fill (workers)", .field = [](Rep const& r) { return r.times.fillUs; }},
            {.name = "groups (workers)", .field = [](Rep const& r) { return r.times.groupsUs; }},
            {.name = "overlap", .field = [](Rep const& r) { return r.times.overlapUs; }},
            {.name = "merge", .field = [](Rep const& r) { return r.times.mergeUs; }},
            {.name = "groups_free", .field = [](Rep const& r) { return r.times.groupsFreeUs; }},
            {.name = "pass0 other",
             .field =
                 [](Rep const& r) {
                     return r.times.pass0Us - r.times.scheduleUs - r.times.fillUs -
                         r.times.groupsUs - r.times.overlapUs - r.times.mergeUs -
                         r.times.groupsFreeUs;
                 }},
            {.name = "accum_apply", .field = [](Rep const& r) { return r.times.accumApplyUs; }},
            {.name = "accum_free", .field = [](Rep const& r) { return r.times.accumFreeUs; }},
            {.name = "skiplist", .field = [](Rep const& r) { return r.times.skipListUs; }},
            {.name = "flush", .field = [](Rep const& r) { return r.times.flushUs; }},
            {.name = "unshare", .field = [](Rep const& r) { return r.times.unshareUs; }},
            {.name = "accepted", .field = [](Rep const& r) { return r.times.acceptedUs; }},
            {.name = "store_ledger", .field = [](Rep const& r) { return r.storeUs; }},
            {.name = "build other",
             .field =
                 [](Rep const& r) {
                     return r.buildUs - r.times.pass0Us - r.times.accumApplyUs -
                         r.times.accumFreeUs - r.times.skipListUs - r.times.flushUs -
                         r.times.unshareUs - r.times.acceptedUs;
                 }},
            {.name = "serial (build - fill - groups + store_ledger)",
             .field =
                 [](Rep const& r) {
                     return r.buildUs - r.times.fillUs - r.times.groupsUs + r.storeUs;
                 }},
        };
        log << label << " serial pieces us/tx (best of " << reps.size() << "):";
        for (auto const& piece : kPieces)
            log << " " << piece.name << " " << perTx(piece.field) << ";";
        log << std::endl;
        for (auto const& r : reps)
        {
            log << "  txs=" << r.txs << " canonical_us=" << r.canonicalUs
                << " pass0_us=" << r.times.pass0Us << " schedule_us=" << r.times.scheduleUs
                << " fill_us=" << r.times.fillUs << " groups_us=" << r.times.groupsUs
                << " overlap_us=" << r.times.overlapUs << " merge_us=" << r.times.mergeUs
                << " groupsfree_us=" << r.times.groupsFreeUs << " build_us=" << r.buildUs
                << " accum_apply_us=" << r.times.accumApplyUs
                << " accumfree_us=" << r.times.accumFreeUs << " skiplist_us=" << r.times.skipListUs
                << " flush_us=" << r.times.flushUs << " unshare_us=" << r.times.unshareUs
                << " accepted_us=" << r.times.acceptedUs << " storeledger_us=" << r.storeUs
                << " txq_us=" << r.txqUs << " write_us=" << r.writeUs << " written=" << r.written
                << std::endl;
        }
    }

    // Flush the same 2 * kPayments AccountRoot updates over `base` three ways, interleaved so
    // that machine load hits each alike: storing every node (the old path), deferring the
    // stores, and deferring them while hashing the root's subtrees on kFlushWorkers threads.
    void
    flushAB(
        Ledger const& base,
        node_store::Database& db,
        std::vector<AccountID> const& ids,
        beast::XorShiftEngine& rng)
    {
        static constexpr unsigned kFlushWorkers = 8;
        std::uniform_int_distribution<std::size_t> pick(0, ids.size() - 1);
        std::int64_t best[3] = {-1, -1, -1};
        for (int r = 0; r < kReps; ++r)
        {
            for (int mode = 0; mode < 3; ++mode)
            {
                auto map = base.stateMap().snapShot(true);
                for (std::size_t i = 0; i < 2 * kPayments; ++i)
                {
                    auto const& id = ids[pick(rng)];
                    auto sle = std::make_shared<SLE>(keylet::account(id));
                    sle->setAccountID(sfAccount, id);
                    sle->setFieldAmount(
                        sfBalance,
                        STAmount{XRPAmount{
                            static_cast<std::int64_t>(1'000'000'000 + (rng() % 1'000'000))}});
                    sle->setFieldU32(sfSequence, 2);
                    auto const ser = sle->getSerializer();
                    map->updateGiveItem(
                        SHAMapNodeType::TnAccountState, makeShamapitem(sle->key(), ser.slice()));
                }
                node_store::Batch nodes;
                auto const start = std::chrono::steady_clock::now();
                if (mode == 0)
                {
                    map->flushDirty(NodeObjectType::AccountNode);
                }
                else
                {
                    map->flushDirty(
                        NodeObjectType::AccountNode, nodes, mode == 1 ? 1 : kFlushWorkers);
                }
                auto const us = perf::elapsedUs(start);
                if (best[mode] < 0 || us < best[mode])
                    best[mode] = us;
                if (!nodes.empty())
                    db.storeDeferred(std::move(nodes), base.seq() + 1);
                db.waitDeferredWrites();
            }
        }
        log << "state map flush of " << 2 * kPayments << " updates (best of " << kReps
            << ", ms): stored " << best[0] / 1000.0 << ", deferred " << best[1] / 1000.0
            << ", deferred on " << kFlushWorkers << " threads " << best[2] / 1000.0 << std::endl;
    }

public:
    void
    run() override
    {
        using namespace jtx;
        namespace fs = std::filesystem;

        auto const dir = fs::temp_directory_path() / "xrpl_build_ledger_bench";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);

        {
            auto cfg = envconfig();
            cfg->overwrite(Sections::kNodeDatabase, Keys::kType, "NuDB");
            cfg->overwrite(Sections::kNodeDatabase, Keys::kPath, dir.string());
            Env env{*this, std::move(cfg)};
            env.close();
            auto& app = env.app();
            auto const j = app.getJournal("BuildLedgerBench");

            // Parent: kAccounts AccountRoots, the first kPayments of them keyed senders.
            std::vector<Account> senders;
            senders.reserve(kPayments);
            std::vector<AccountID> ids;
            ids.reserve(kAccounts);
            for (std::size_t i = 0; i < kPayments; ++i)
            {
                senders.emplace_back("bench" + std::to_string(i), KeyType::Ed25519);
                ids.push_back(senders.back().id());
            }
            beast::XorShiftEngine rng{20261023};
            while (ids.size() < kAccounts)
            {
                AccountID id;
                for (auto& b : id)
                    b = static_cast<std::uint8_t>(rng());
                ids.push_back(id);
            }

            auto const closed = env.app().getLedgerMaster().getClosedLedger();
            auto const resolution = closed->header().closeTimeResolution;
            auto const parentClose = closed->header().closeTime + resolution;
            auto parent = std::make_shared<Ledger>(*closed, parentClose);
            for (auto const& id : ids)
            {
                auto sle = std::make_shared<SLE>(keylet::account(id));
                sle->setAccountID(sfAccount, id);
                sle->setFieldAmount(sfBalance, STAmount{XRPAmount{1'000'000'000}});
                sle->setFieldU32(sfSequence, 1);
                parent->rawInsert(sle);
            }
            parent->updateSkipList();
            parent->stateMap().flushDirty(NodeObjectType::AccountNode);
            parent->txMap().flushDirty(NodeObjectType::TransactionNode);
            parent->unshare();
            BEAST_EXPECT(parent->setAccepted(parentClose, resolution, true));
            std::shared_ptr<Ledger const> const base = parent;

            std::uniform_int_distribution<std::size_t> pick(0, kAccounts - 1);
            std::vector<Rep> reps;
            for (int r = 0; r < kReps; ++r)
            {
                // Amounts differ per rep so each ledger stores new nodes.
                std::vector<std::shared_ptr<STTx const>> txs;
                txs.reserve(kPayments);
                for (std::size_t i = 0; i < kPayments; ++i)
                {
                    auto to = ids[pick(rng)];
                    if (to == senders[i].id())
                        to = ids[(i + 1) % kAccounts];
                    txs.push_back(
                        transactions::PaymentBuilder{
                            senders[i].id(), to, STAmount{XRPAmount{1'000'000 + r}}}
                            .setSequence(1)
                            .setFee(XRPAmount{10})
                            .build(senders[i].pk(), senders[i].sk())
                            .getSTTx());
                }
                // The consensus tx set, as peers hash it.
                SHAMap txSet{SHAMapType::TRANSACTION, app.getNodeFamily()};
                txSet.setUnbacked();
                for (auto const& tx : txs)
                {
                    Serializer s;
                    tx->add(s);
                    txSet.addItem(
                        SHAMapNodeType::TnTransactionNm,
                        makeShamapitem(tx->getTransactionID(), s.slice()));
                }

                // Batches this node holds carry the Payments, as on a validator.
                TxBatchStore store{1};
                for (std::size_t first = 0; first < txs.size(); first += kTxBatchMaxTxs)
                {
                    auto batch = std::make_shared<TxBatch>(senders[0].pk());
                    batch->seq = first + 1;
                    batch->ledgerSeq = base->seq() + 1;
                    auto const last = std::min(txs.size(), first + kTxBatchMaxTxs);
                    batch->txs.assign(txs.begin() + first, txs.begin() + last);
                    std::vector<uint256> ids;
                    for (auto const& tx : batch->txs)
                        ids.push_back(tx->getTransactionID());
                    batch->digest = txBatchDigest(batch->author, batch->seq, batch->ledgerSeq, ids);
                    store.add(batch, TxBatchStore::Clock::now());
                }

                // The open ledger's reads of these Payments, untimed.
                {
                    CachedLedger const open(base, app.getCachedSLEs());
                    for (auto const& tx : txs)
                    {
                        open.read(keylet::account(tx->getAccountID(sfAccount)));
                        open.read(keylet::account(tx->getAccountID(sfDestination)));
                    }
                }

                Rep rep;
                std::set<TxID> failed;
                auto const canonicalStart = std::chrono::steady_clock::now();
                CanonicalTXSet set{txSet.getHash().asUInt256()};
                ParsedTxs parsed;
                {
                    std::vector<uint256> ids;
                    txSet.visitLeaves([&ids](boost::intrusive_ptr<SHAMapItem const> const& item) {
                        ids.push_back(item->key());
                    });
                    store.findTxs(ids, parsed);
                }
                addConsensusTxs(txSet, parsed, set, failed, j);
                rep.canonicalUs = perf::elapsedUs(canonicalStart);

                auto const storedBefore = app.getNodeStore().getStoreCount();
                auto const start = std::chrono::steady_clock::now();
                auto const built = buildLedger(
                    base,
                    parentClose + resolution * (r + 1),
                    true,
                    resolution,
                    app,
                    set,
                    failed,
                    j,
                    &rep.times);
                rep.buildUs = perf::elapsedUs(start);

                auto const txqStart = std::chrono::steady_clock::now();
                app.getTxQ().processClosedLedger(app, *built, false, &parsed);
                rep.txqUs = perf::elapsedUs(txqStart);

                auto const storeStart = std::chrono::steady_clock::now();
                app.getLedgerMaster().storeLedger(built);
                rep.storeUs = perf::elapsedUs(storeStart);

                auto const writeStart = std::chrono::steady_clock::now();
                app.getNodeStore().waitDeferredWrites();
                rep.written = app.getNodeStore().getStoreCount() - storedBefore;
                rep.writeUs = perf::elapsedUs(writeStart);

                rep.txs = std::distance(built->txs.begin(), built->txs.end());
                BEAST_EXPECT(rep.txs == kPayments);
                BEAST_EXPECT(failed.empty());
                reps.push_back(rep);
            }
            print("buildLedger", reps);

            flushAB(*base, app.getNodeStore(), ids, rng);
        }
        fs::remove_all(dir, ec);
    }
};

BEAST_DEFINE_TESTSUITE_MANUAL(BuildLedgerBench, app, xrpl);

}  // namespace xrpl::test
