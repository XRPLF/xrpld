#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/pay.h>
#include <test/jtx/seq.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/xor_shift_engine.h>
#include <xrpl/config/Constants.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * buildLedger hands the nodes of the maps it builds to the NodeStore without
 * writing them to the backend; the hashes are those a synchronous flush gives,
 * and every node is fetchable before and after the write.
 */
class BuildLedgerFlush_test : public beast::unit_test::Suite
{
    static constexpr int kAccounts = 24;

    // Holds the NodeStore writer inside the report of a one-object batch until released, so
    // batches deferred meanwhile stay in memory.
    class WriterHold
    {
        std::mutex m_;
        std::condition_variable cv_;
        bool entered_ = false;
        bool released_ = false;

    public:
        explicit WriterHold(node_store::Database& db)
        {
            db.storeDeferred(
                {NodeObject::createObject(NodeObjectType::Unknown, Blob{1, 2, 3}, UInt256{1})},
                1,
                [this](std::size_t, std::chrono::microseconds) {
                    std::unique_lock lock(m_);
                    entered_ = true;
                    cv_.notify_all();
                    cv_.wait(lock, [this] { return released_; });
                });
            std::unique_lock lock(m_);
            cv_.wait(lock, [this] { return entered_; });
        }

        WriterHold(WriterHold const&) = delete;
        WriterHold&
        operator=(WriterHold const&) = delete;

        ~WriterHold()
        {
            release();
        }

        void
        release()
        {
            std::scoped_lock const lock(m_);
            released_ = true;
            cv_.notify_all();
        }
    };

    struct Fixture
    {
        jtx::Env env;
        std::vector<jtx::Account> accounts;

        explicit Fixture(beast::unit_test::Suite& suite) : Fixture(suite, jtx::envconfig())
        {
        }

        Fixture(beast::unit_test::Suite& suite, std::unique_ptr<Config> config)
            : env(suite, std::move(config))
        {
            using namespace jtx;
            for (int i = 0; i < kAccounts; ++i)
                accounts.emplace_back("acct" + std::to_string(i));
            for (auto const& a : accounts)
                env.fund(XRP(10'000), a);
            env.close();
            env.app().getJobQueue().rendezvous();
        }
    };

    // A random set of payments over the fixture's accounts against `parent`, some of
    // which fail or retry (amount above balance, sequence gaps).
    static CanonicalTXSet
    randomTxs(Fixture& fx, Ledger const& parent, beast::XorShiftEngine& rng)
    {
        using namespace jtx;
        std::uniform_int_distribution<int> pick(0, kAccounts - 1);
        std::uniform_int_distribution<int> count(1, 60);
        std::uniform_int_distribution<int> amount(1, 12'000);
        std::uniform_int_distribution<int> skip(0, 19);
        std::map<AccountID, std::uint32_t> seqs;
        CanonicalTXSet set{parent.header().hash};
        auto const n = count(rng);
        for (int i = 0; i < n; ++i)
        {
            auto const& from = fx.accounts[pick(rng)];
            auto const& to = fx.accounts[pick(rng)];
            if (from.id() == to.id())
                continue;
            auto [it, inserted] = seqs.try_emplace(from.id(), 0);
            if (inserted)
                it->second = (*parent.read(keylet::account(from.id())))[sfSequence];
            auto const s = it->second + (skip(rng) == 0 ? 1 : 0);
            it->second = s + 1;
            set.insert(fx.env.jt(pay(from, to, XRP(amount(rng))), Fee(10), Seq(s)).stx);
        }
        return set;
    }

    static std::shared_ptr<Ledger>
    build(
        Fixture& fx,
        std::shared_ptr<Ledger const> const& parent,
        CanonicalTXSet& set,
        BuildLedgerTimes* times = nullptr)
    {
        std::set<TxID> failed;
        auto const res = parent->header().closeTimeResolution;
        return buildLedger(
            parent,
            parent->header().closeTime + res,
            true,
            res,
            fx.env.app(),
            set,
            failed,
            fx.env.journal,
            times);
    }

    // Visit every node of both maps of `ledger`.
    template <class F>
    static void
    forEachNode(Ledger const& ledger, F&& f)
    {
        for (SHAMap const* map : {&ledger.stateMap(), &ledger.txMap()})
        {
            map->visitNodes([&](SHAMapTreeNode& node) {
                f(node);
                return true;
            });
        }
    }

    static Blob
    serialized(SHAMapTreeNode const& node)
    {
        Serializer s;
        node.serializeWithPrefix(s);
        return s.modData();
    }

    void
    testHashesMatchReplay()
    {
        testcase("built hashes equal the replayed ledger's");
        Fixture fx(*this);
        beast::XorShiftEngine rng{20261023};
        std::shared_ptr<Ledger const> parent = fx.env.app().getLedgerMaster().getClosedLedger();
        for (int round = 0; round < 25; ++round)
        {
            auto set = randomTxs(fx, *parent, rng);
            auto const built = build(fx, parent, set);
            auto const replayed =
                buildLedger(LedgerReplay(parent, built), TapNone, fx.env.app(), fx.env.journal);
            BEAST_EXPECT(built->header().hash == replayed->header().hash);
            BEAST_EXPECT(built->header().accountHash == replayed->header().accountHash);
            BEAST_EXPECT(built->header().txHash == replayed->header().txHash);
            parent = built;
        }
    }

    void
    testFetchableBeforeWrite()
    {
        testcase("every node of a built ledger is fetchable before the write");
        Fixture fx(*this);
        auto& db = fx.env.app().getNodeStore();
        beast::XorShiftEngine rng{7};
        std::shared_ptr<Ledger const> const parent =
            fx.env.app().getLedgerMaster().getClosedLedger();
        auto set = randomTxs(fx, *parent, rng);

        // The writer is held, so the build's nodes stay in memory.
        WriterHold hold(db);
        auto const storedBefore = db.getStoreCount();
        auto const built = build(fx, parent, set);
        BEAST_EXPECT(db.getStoreCount() == storedBefore);

        // A peer's TMGetObjectByHash reads through Database::fetchNodeObject.
        std::size_t nodes = 0;
        std::size_t found = 0;
        forEachNode(*built, [&](SHAMapTreeNode& node) {
            ++nodes;
            auto const obj = db.fetchNodeObject(node.getHash().asUInt256(), built->seq());
            if (obj && obj->getData() == serialized(node))
                ++found;
        });
        BEAST_EXPECT(nodes > 0);
        BEAST_EXPECT(found == nodes);
        BEAST_EXPECT(db.deferredCount() > 0);

        // The reader threads' path, used when a peer's ledger request misses the cache.
        std::mutex m;
        std::condition_variable cv;
        std::size_t asked = 0;
        std::size_t answered = 0;
        std::size_t asyncFound = 0;
        forEachNode(*built, [&](SHAMapTreeNode& node) {
            ++asked;
            db.asyncFetch(
                node.getHash().asUInt256(),
                built->seq(),
                [&, data = serialized(node)](std::shared_ptr<NodeObject> const& obj) {
                    std::scoped_lock const lock(m);
                    if (obj && obj->getData() == data)
                        ++asyncFound;
                    ++answered;
                    cv.notify_all();
                });
        });
        {
            std::unique_lock lock(m);
            cv.wait(lock, [&] { return answered == asked; });
        }
        BEAST_EXPECT(asyncFound == nodes);

        // After the write every node is in the backend and still fetchable.
        hold.release();
        db.waitDeferredWrites();
        BEAST_EXPECT(db.deferredCount() == 0);
        BEAST_EXPECT(db.getStoreCount() > storedBefore);
        found = 0;
        forEachNode(*built, [&](SHAMapTreeNode& node) {
            auto const obj = db.fetchNodeObject(node.getHash().asUInt256(), built->seq());
            if (obj && obj->getData() == serialized(node))
                ++found;
        });
        BEAST_EXPECT(found == nodes);
    }

    void
    testConsensusWritesAfterAccept()
    {
        testcase("a closed ledger's nodes are written by the NodeStore writer");
        using namespace jtx;
        Fixture fx(*this);
        auto& db = fx.env.app().getNodeStore();
        for (int i = 0; i + 1 < kAccounts; i += 2)
            fx.env(pay(fx.accounts[i], fx.accounts[i + 1], XRP(1)));
        auto const storedBefore = db.getStoreCount();
        fx.env.close();
        fx.env.app().getJobQueue().rendezvous();
        db.waitDeferredWrites();

        BEAST_EXPECT(db.deferredCount() == 0);
        BEAST_EXPECT(db.getStoreCount() > storedBefore);
        auto const closed = fx.env.app().getLedgerMaster().getClosedLedger();
        std::size_t nodes = 0;
        std::size_t found = 0;
        forEachNode(*closed, [&](SHAMapTreeNode& node) {
            ++nodes;
            auto const obj = db.fetchNodeObject(node.getHash().asUInt256(), closed->seq());
            if (obj && obj->getData() == serialized(node))
                ++found;
        });
        BEAST_EXPECT(nodes > 0);
        BEAST_EXPECT(found == nodes);
    }

    void
    testBuildWaitsAboveLimit()
    {
        testcase("a build waits while more than max_deferred_objects are unwritten");
        std::size_t const limit = 10'000;
        Fixture fx(*this, jtx::envconfig([&](std::unique_ptr<Config> cfg) {
            cfg->section(Sections::kNodeDatabase)
                .set(Keys::kMaxDeferredObjects, std::to_string(limit));
            return cfg;
        }));
        auto& db = fx.env.app().getNodeStore();
        BEAST_EXPECT(db.maxDeferredObjects() == limit);
        beast::XorShiftEngine rng{11};
        std::shared_ptr<Ledger const> const parent =
            fx.env.app().getLedgerMaster().getClosedLedger();
        auto set = randomTxs(fx, *parent, rng);

        // With the writer held, one object above the limit stays unwritten.
        WriterHold hold(db);
        node_store::Batch above;
        for (std::size_t i = 0; i <= limit; ++i)
        {
            above.push_back(
                NodeObject::createObject(NodeObjectType::Unknown, Blob{1, 2, 3}, UInt256{i + 2}));
        }
        db.storeDeferred(std::move(above), 2);
        BEAST_EXPECT(db.deferredCount() == limit + 1);

        BuildLedgerTimes times;
        std::atomic<bool> built{false};
        std::thread builder([&] {
            build(fx, parent, set, &times);
            built = true;
        });

        // The build waits until the writer is released.
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (db.deferredWaits() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        BEAST_EXPECT(db.deferredWaits() == 1);
        BEAST_EXPECT(!built.load());

        hold.release();
        builder.join();
        BEAST_EXPECT(built.load());
        BEAST_EXPECT(times.deferWaitUs > 0);
        BEAST_EXPECT(db.deferredWaits() == 1);
        db.waitDeferredWrites();
        BEAST_EXPECT(db.deferredCount() == 0);
    }

public:
    void
    run() override
    {
        testHashesMatchReplay();
        testFetchableBeforeWrite();
        testConsensusWritesAfterAccept();
        testBuildWaitsAboveLimit();
    }
};

BEAST_DEFINE_TESTSUITE(BuildLedgerFlush, app, xrpl);

}  // namespace xrpl::test
