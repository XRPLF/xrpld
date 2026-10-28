#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/noop.h>
#include <test/jtx/offer.h>
#include <test/jtx/pay.h>
#include <test/jtx/trust.h>

#include <xrpld/app/ledger/AcceptedLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/AcceptedLedgerTx.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/protocol/Fees.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/rdb/RelationalDatabase.h>
#include <xrpl/shamap/Family.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapItem.h>
#include <xrpl/shamap/SHAMapMissingNode.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace xrpl::test {

namespace {

/**
 * Forwards to a closed ledger and counts the state lookups made through it.
 */
class CountingView : public ReadView
{
public:
    explicit CountingView(std::shared_ptr<ReadView const> base) : base_(std::move(base))
    {
    }

    [[nodiscard]] std::size_t
    stateReads() const
    {
        return stateReads_.load();
    }

    [[nodiscard]] LedgerHeader const&
    header() const override
    {
        return base_->header();
    }

    [[nodiscard]] bool
    open() const override
    {
        return base_->open();
    }

    [[nodiscard]] Fees const&
    fees() const override
    {
        return base_->fees();
    }

    [[nodiscard]] Rules const&
    rules() const override
    {
        return base_->rules();
    }

    [[nodiscard]] bool
    exists(Keylet const& k) const override
    {
        ++stateReads_;
        return base_->exists(k);
    }

    [[nodiscard]] std::optional<key_type>
    succ(key_type const& key, std::optional<key_type> const& last) const override
    {
        ++stateReads_;
        return base_->succ(key, last);
    }

    [[nodiscard]] SLE::const_pointer
    read(Keylet const& k) const override
    {
        ++stateReads_;
        return base_->read(k);
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesBegin() const override
    {
        return base_->slesBegin();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesEnd() const override
    {
        return base_->slesEnd();
    }

    [[nodiscard]] std::unique_ptr<SlesType::IterBase>
    slesUpperBound(key_type const& key) const override
    {
        return base_->slesUpperBound(key);
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsBegin() const override
    {
        return base_->txsBegin();
    }

    [[nodiscard]] std::unique_ptr<TxsType::IterBase>
    txsEnd() const override
    {
        return base_->txsEnd();
    }

    [[nodiscard]] bool
    txExists(key_type const& key) const override
    {
        return base_->txExists(key);
    }

    [[nodiscard]] TxType
    txRead(key_type const& key) const override
    {
        return base_->txRead(key);
    }

private:
    std::shared_ptr<ReadView const> base_;
    mutable std::atomic<std::size_t> stateReads_{0};
};

}  // namespace

class AcceptedLedger_test : public beast::unit_test::Suite
{
    void
    testNoJsonAtConstruction()
    {
        testcase("no JSON at construction");

        using namespace jtx;

        Env env{*this};
        Account const gw{"gw"};
        Account const alice{"alice"};
        auto const usd = gw["USD"];

        env.fund(XRP(10'000), gw, alice);
        env.close();
        env(trust(alice, usd(1'000)));
        env(pay(gw, alice, usd(100)));
        env.close();

        // TakerGets is issued by gw, so the offer is not self funded and its
        // JSON carries owner_funds, which is read from the ledger state.
        env(offer(alice, XRP(10), usd(10)));
        env.close();

        auto const view = std::make_shared<CountingView>(env.closed());
        AcceptedLedger const accepted(view);

        if (!BEAST_EXPECT(accepted.size() == 1))
            return;
        BEAST_EXPECT(view->stateReads() == 0);

        auto const& tx = **accepted.begin();
        auto const json = tx.getJson(*view);
        BEAST_EXPECT(view->stateReads() > 0);

        auto expectedTx = tx.getTxn()->getJson(JsonOptions::Values::None);
        expectedTx[jss::owner_funds] = "100";
        BEAST_EXPECT(json[jss::transaction] == expectedTx);
        BEAST_EXPECT(json[jss::meta] == tx.getMeta().getJson(JsonOptions::Values::None));
        BEAST_EXPECT(
            json[jss::raw_meta] == strHex(tx.getMeta().getAsObject().getSerializer().peekData()));
        BEAST_EXPECT(json[jss::result] == transHuman(tesSUCCESS));
        BEAST_EXPECT(json[jss::affected].isArray());
        bool aliceAffected = false;
        for (auto const& account : json[jss::affected])
            aliceAffected = aliceAffected || account == alice.human();
        BEAST_EXPECT(aliceAffected);
    }

    void
    testSaveValidatedLedger(bool useTxTables)
    {
        testcase(std::string("save validated ledger, tx tables ") + (useTxTables ? "on" : "off"));

        using namespace jtx;

        Env env{*this, envconfig([useTxTables](std::unique_ptr<Config> cfg) {
                    cfg->setUseTxTables(useTxTables);
                    return cfg;
                })};
        Account const alice{"alice"};

        env.fund(XRP(10'000), alice);
        env.close();
        env(noop(alice));
        env.close();
        env.app().getJobQueue().rendezvous();

        auto const ledger = env.app().getLedgerMaster().getClosedLedger();
        auto const hash = ledger->header().hash;
        auto const seq = ledger->header().seq;
        auto& cache = env.app().getAcceptedLedgerCache();
        auto& db = env.app().getRelationalDatabase();

        // Drop what the close stored, so the save below is the only writer.
        cache.clear();
        if (useTxTables)
            db.deleteTransactionByLedgerSeq(seq);
        auto const txCount = useTxTables ? db.getTransactionCount() : 0;

        BEAST_EXPECT(db.saveValidatedLedger(ledger, true));
        BEAST_EXPECT(db.getHashByIndex(seq) == hash);

        if (useTxTables)
        {
            BEAST_EXPECT(cache.fetch(hash) != nullptr);
            BEAST_EXPECT(db.getTransactionCount() == txCount + 1);
        }
        else
        {
            BEAST_EXPECT(cache.fetch(hash) == nullptr);
        }
    }

    void
    testSaveMissingTxNode()
    {
        testcase("save validated ledger, tx tables off, missing transaction node");

        using namespace jtx;

        Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                    cfg->setUseTxTables(false);
                    return cfg;
                })};
        env.fund(XRP(10'000), Account{"alice"});
        env.close();
        env.app().getJobQueue().rendezvous();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        auto& family = env.app().getNodeFamily();

        // A transaction map whose root is in the node store and whose leaves are not.
        SHAMap txs(SHAMapType::TRANSACTION, family);
        for (std::uint8_t i = 1; i <= 2; ++i)
        {
            Blob const data(64, i);
            BEAST_EXPECT(txs.addItem(
                SHAMapNodeType::TnTransactionMd, makeShamapitem(uint256{i}, makeSlice(data))));
        }
        LedgerHeader info = parent->header();
        info.seq += 100;
        info.txHash = txs.getHash().asUInt256();
        info.hash = calculateLedgerHash(info);
        {
            Serializer wire;
            txs.serializeRoot(wire);
            auto const root = SHAMapTreeNode::makeFromWire(wire.slice());
            Serializer s;
            root->serializeWithPrefix(s);
            family.db().store(
                NodeObjectType::TransactionNode, std::move(s.modData()), info.txHash, info.seq);
        }

        bool loaded = false;
        auto const ledger = std::make_shared<Ledger>(
            info,
            loaded,
            false,
            parent->rules(),
            parent->fees(),
            family,
            env.app().getJournal("Ledger"));
        BEAST_EXPECT(loaded);
        BEAST_EXPECT(ledger->txMap().getHash().asUInt256() == info.txHash);

        auto& db = env.app().getRelationalDatabase();
        BEAST_EXPECT(!db.saveValidatedLedger(ledger, true));
        BEAST_EXPECT(db.getHashByIndex(info.seq) != info.hash);
    }

public:
    void
    run() override
    {
        testNoJsonAtConstruction();
        testSaveValidatedLedger(false);
        testSaveValidatedLedger(true);
        testSaveMissingTxNode();
    }
};

BEAST_DEFINE_TESTSUITE(AcceptedLedger, app, xrpl);

}  // namespace xrpl::test
