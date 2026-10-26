#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/pay.h>

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>

#include <xrpl/basics/CountedObject.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/CanonicalTXSet.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/STTx.h>

#include <cstddef>
#include <future>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <string_view>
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

    static int
    counter(std::string_view name)
    {
        for (auto const& [n, count] : CountedObjects::getInstance().getCounts(0))
        {
            if (n == name)
                return count;
        }
        return 0;
    }

    static std::shared_ptr<Ledger>
    build(
        jtx::Env& env,
        std::shared_ptr<Ledger const> const& parent,
        std::vector<std::shared_ptr<STTx const>> const& txs)
    {
        CanonicalTXSet set{parent->header().hash};
        for (auto const& tx : txs)
            set.insert(tx);
        std::set<TxID> failed;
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
        auto const hitsBefore = counter("CachedView::hit");
        auto const warm = build(env, parent, txs);
        BEAST_EXPECT(counter("CachedView::hit") > hitsBefore);
        // Every entry the build read was already cached by the open ledger.
        BEAST_EXPECT(cache.size() == cachedBefore);

        cache.clear();
        auto const cold = build(env, parent, txs);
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

public:
    void
    run() override
    {
        testReadsOpenLedgerEntriesFromCache();
        testReleasesViewsOnJob();
    }
};

BEAST_DEFINE_TESTSUITE(BuildLedger, app, xrpl);

}  // namespace xrpl::test
