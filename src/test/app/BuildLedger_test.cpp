#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/pay.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>

#include <cstddef>
#include <exception>
#include <future>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace xrpl::test {

/**
 * buildLedger reads the parent's ledger entries through CachedSLEs, so entries the
 * open ledger already deserialized are not deserialized again, and the built
 * ledger is the one a build that reads every entry from the ledger gives.
 */
class BuildLedger_test : public beast::unit_test::Suite
{
    static constexpr int kAccounts = 24;

    static std::shared_ptr<Ledger>
    build(
        jtx::Env& env,
        std::shared_ptr<Ledger const> const& parent,
        std::vector<std::shared_ptr<STTx const>> const& txs)
    {
        std::set<TxID> failed;
        return build(env, parent, txs, failed);
    }

    static std::shared_ptr<Ledger>
    build(
        jtx::Env& env,
        std::shared_ptr<Ledger const> const& parent,
        std::vector<std::shared_ptr<STTx const>> const& txs,
        std::set<TxID>& failed)
    {
        CanonicalTXSet set{parent->header().hash};
        for (auto const& tx : txs)
            set.insert(tx);
        auto const res = parent->header().closeTimeResolution;
        return buildLedger(
            parent,
            parent->header().closeTime + res,
            true,
            res,
            env.app(),
            set,
            failed,
            env.journal);
    }

    void
    testReadsOpenLedgerEntriesFromCache()
    {
        testcase("a build reads the entries the open ledger read from CachedSLEs");
        using namespace jtx;
        Env env{*this};
        // Only a parallel build reads through CachedSLEs; a serial one reads through a
        // BuildReadView.
        env.app().config().parallelApplyEnabled = true;
        std::vector<Account> accounts;
        accounts.reserve(kAccounts);
        for (int i = 0; i < kAccounts; ++i)
            accounts.emplace_back("acct" + std::to_string(i));
        for (auto const& a : accounts)
            env.fund(XRP(10'000), a);
        env.close();
        env.app().getJobQueue().rendezvous();

        // The open ledger reads every sender and destination through CachedSLEs.
        for (int i = 0; i + 1 < kAccounts; ++i)
            env(pay(accounts[i], accounts[i + 1], XRP(1 + i)));
        std::shared_ptr<Ledger const> const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        for (auto const& [tx, meta] : env.app().getOpenLedger().current()->txs)
            txs.push_back(tx);
        BEAST_EXPECT(txs.size() == kAccounts - 1);

        auto& cache = env.app().getCachedSLEs();
        auto const cachedBefore = cache.size();
        auto const warm = build(env, parent, txs);
        // Every entry the build read was already cached by the open ledger.
        BEAST_EXPECT(cache.size() == cachedBefore);

        cache.clear();
        auto const cold = build(env, parent, txs);
        // The build read every sender and destination through CachedSLEs.
        BEAST_EXPECT(cache.size() >= kAccounts);
        BEAST_EXPECT(warm->header().hash == cold->header().hash);
        BEAST_EXPECT(warm->header().accountHash == cold->header().accountHash);
        BEAST_EXPECT(warm->header().txHash == cold->header().txHash);
        BEAST_EXPECT(std::distance(warm->txs.begin(), warm->txs.end()) == kAccounts - 1);

        auto const replayed =
            buildLedger(LedgerReplay(parent, warm), TapNone, env.app(), env.journal);
        BEAST_EXPECT(replayed->header().hash == warm->header().hash);
    }

    void
    testReleasesViewsOnJob()
    {
        testcase("a build frees its views on a releaseViews job");
        using namespace jtx;
        Env env{*this};
        std::vector<Account> accounts;
        accounts.reserve(kAccounts);
        for (int i = 0; i < kAccounts; ++i)
            accounts.emplace_back("acct" + std::to_string(i));
        for (auto const& a : accounts)
            env.fund(XRP(10'000), a);
        env.close();
        for (int i = 0; i + 1 < kAccounts; ++i)
            env(pay(accounts[i], accounts[i + 1], XRP(1 + i)));
        std::shared_ptr<Ledger const> const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        for (auto const& [tx, meta] : env.app().getOpenLedger().current()->txs)
            txs.push_back(tx);
        auto& jobs = env.app().getJobQueue();
        jobs.rendezvous();

        // A job holding the one releaseViews slot keeps the build's release waiting.
        std::promise<void> open;
        auto const gate = open.get_future().share();
        BEAST_EXPECT(jobs.addJob(JtReleaseViews, "holdRelease", [gate] { gate.wait(); }));
        auto const built = build(env, parent, txs);
        BEAST_EXPECT(std::distance(built->txs.begin(), built->txs.end()) == kAccounts - 1);
        BEAST_EXPECT(jobs.getJobCount(JtReleaseViews) >= 1);

        open.set_value();
        jobs.rendezvous();
        BEAST_EXPECT(jobs.getJobCountTotal(JtReleaseViews) == 0);
    }

    void
    testPseudoTransactionKeepsScheduledPass()
    {
        testcase("a pseudo-transaction among the payments keeps the scheduled pass");
        using namespace jtx;
        Env env{*this};
        env.app().config().parallelApplyEnabled = true;
        std::vector<Account> accounts;
        accounts.reserve(kAccounts);
        for (int i = 0; i < kAccounts; ++i)
            accounts.emplace_back("acct" + std::to_string(i));
        for (auto const& a : accounts)
            env.fund(XRP(10'000), a);
        env.close();
        for (int i = 0; i + 1 < kAccounts; ++i)
            env(pay(accounts[i], accounts[i + 1], XRP(1 + i)));
        std::shared_ptr<Ledger const> const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        for (auto const& [tx, meta] : env.app().getOpenLedger().current()->txs)
            txs.push_back(tx);

        // The EnableAmendment vote of the ledger after a flag ledger.
        uint256 const amendment{1};
        txs.push_back(std::make_shared<STTx const>(ttAMENDMENT, [&](STObject& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfAmendment, amendment);
            obj.setFieldU32(sfLedgerSequence, parent->header().seq + 1);
            obj.setFieldU32(sfFlags, tfGotMajority);
        }));
        env.app().getJobQueue().rendezvous();

        CanonicalTXSet set{parent->header().hash};
        for (auto const& tx : txs)
            set.insert(tx);
        std::set<TxID> failed;
        BuildLedgerTimes times;
        auto const res = parent->header().closeTimeResolution;
        auto const built = buildLedger(
            parent,
            parent->header().closeTime + res,
            true,
            res,
            env.app(),
            set,
            failed,
            env.journal,
            &times);

        BEAST_EXPECT(failed.empty());
        BEAST_EXPECT(std::distance(built->txs.begin(), built->txs.end()) == kAccounts);
        auto const amendments = built->read(keylet::amendments());
        BEAST_EXPECT(
            amendments && amendments->isFieldPresent(sfMajorities) &&
            amendments->getFieldArray(sfMajorities).size() == 1 &&
            amendments->getFieldArray(sfMajorities)[0].getFieldH256(sfAmendment) == amendment);
        // Only the scheduled pass applies conflict groups.
        BEAST_EXPECT(times.groupsUs > 0);
        BEAST_EXPECT(times.mergeUs > 0);
    }

    // A payment from `from` whose Signers array holds a Memo where a Signer belongs, read back
    // from its wire form as a peer's transaction is.
    static std::shared_ptr<STTx const>
    malformedSigners(jtx::Env& env, jtx::Account const& from, jtx::Account const& to)
    {
        STArray signers(sfSigners, 1);
        signers.push_back(STObject::makeInnerObject(sfMemo));
        signers.back().setFieldVL(sfMemoData, Blob{1});
        STTx const tx(ttPAYMENT, [&](STObject& obj) {
            obj.setAccountID(sfAccount, from.id());
            obj.setAccountID(sfDestination, to.id());
            obj.setFieldAmount(sfAmount, STAmount{XRPAmount{1'000'000}});
            obj.setFieldAmount(sfFee, STAmount{env.current()->fees().base});
            obj.setFieldU32(sfSequence, env.seq(from));
            obj.setFieldVL(sfSigningPubKey, Slice{});
            obj.setFieldArray(sfSigners, signers);
        });
        Serializer s;
        tx.add(s);
        SerialIter sit{s.slice()};
        return std::make_shared<STTx const>(sit);
    }

    void
    testMalformedSignersFallsBack()
    {
        testcase("a malformed Signers array is applied serially, not thrown out of the build");
        using namespace jtx;
        Env env{*this};
        std::vector<Account> accounts;
        accounts.reserve(kAccounts);
        for (int i = 0; i < kAccounts; ++i)
            accounts.emplace_back("acct" + std::to_string(i));
        for (auto const& a : accounts)
            env.fund(XRP(10'000), a);
        env.close();
        for (int i = 0; i + 2 < kAccounts; ++i)
            env(pay(accounts[i], accounts[i + 1], XRP(1 + i)));
        std::shared_ptr<Ledger const> const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        for (auto const& [tx, meta] : env.app().getOpenLedger().current()->txs)
            txs.push_back(tx);
        auto const bad = malformedSigners(env, accounts.back(), accounts.front());
        txs.push_back(bad);
        env.app().getJobQueue().rendezvous();

        env.app().config().parallelApplyEnabled = false;
        std::set<TxID> serialFailed;
        auto const serial = build(env, parent, txs, serialFailed);

        env.app().config().parallelApplyEnabled = true;
        std::set<TxID> failed;
        std::shared_ptr<Ledger> parallel;
        try
        {
            parallel = build(env, parent, txs, failed);
        }
        catch (std::exception const& e)
        {
            fail(std::string("buildLedger threw: ") + e.what());
            return;
        }

        BEAST_EXPECT(!parallel->txExists(bad->getTransactionID()));
        BEAST_EXPECT(std::distance(parallel->txs.begin(), parallel->txs.end()) == kAccounts - 2);
        BEAST_EXPECT(failed == serialFailed);
        BEAST_EXPECT(parallel->header().hash == serial->header().hash);
    }

public:
    void
    run() override
    {
        testReadsOpenLedgerEntriesFromCache();
        testReleasesViewsOnJob();
        testPseudoTransactionKeepsScheduledPass();
        testMalformedSignersFallsBack();
    }
};

BEAST_DEFINE_TESTSUITE(BuildLedger, app, xrpl);

}  // namespace xrpl::test
