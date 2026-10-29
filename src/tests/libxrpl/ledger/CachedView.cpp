// CachedView's batched read against its single-entry read, and its exists against the Ledger's.

#include <xrpl/ledger/CachedView.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/core/ServiceRegistry.h>
#include <xrpl/ledger/Ledger.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STLedgerEntry.h>

#include <gtest/gtest.h>
#include <helpers/Account.h>
#include <helpers/TxTest.h>

#include <vector>

namespace xrpl::test {

TEST(CachedView, read_batch_matches_read)
{
    TxTest env;
    Account const a("a"), b("b"), absent("absent");
    for (auto const* acct : {&a, &b})
        env.createAccount(*acct, XRP(10000));
    env.close();

    auto& cache = env.getServiceRegistry().getCachedSLEs();
    std::vector<uint256> const keys{
        keylet::account(a.id()).key, keylet::account(b.id()).key, keylet::account(absent.id()).key};
    // `a` is in CachedSLEs before the batch, `b` is not.
    auto const cachedA =
        CachedLedger(env.getClosedLedgerPtr(), cache).read(keylet::account(a.id()));
    ASSERT_TRUE(cachedA);

    CachedLedger const view(env.getClosedLedgerPtr(), cache);
    std::vector<SLE::const_pointer> out(keys.size());
    view.readBatch(keys, out);

    EXPECT_EQ(out[0].get(), cachedA.get());
    ASSERT_TRUE(out[1]);
    EXPECT_EQ(out[1]->getAccountID(sfAccount), b.id());
    EXPECT_FALSE(out[2]);
    // The batch read `b` into CachedSLEs, so another view reads the same object.
    CachedLedger const later(env.getClosedLedgerPtr(), cache);
    EXPECT_EQ(later.read(keylet::account(b.id())).get(), out[1].get());
    EXPECT_EQ(view.read(keylet::account(b.id())).get(), out[1].get());
    EXPECT_FALSE(view.read(keylet::account(absent.id())));
}

TEST(CachedView, exists_matches_ledger)
{
    TxTest env;
    Account const a("a"), absent("absent");
    env.createAccount(a, XRP(10000));
    env.close();

    auto const ledger = env.getClosedLedgerPtr();
    auto& cache = env.getServiceRegistry().getCachedSLEs();
    // An AccountRoot key named with another entry type, and a key the ledger does not hold.
    Keylet const otherType{ltPERMISSIONED_DOMAIN, keylet::account(a.id()).key};
    Keylet const missing{ltPERMISSIONED_DOMAIN, keylet::account(absent.id()).key};
    ASSERT_TRUE(ledger->exists(otherType));
    ASSERT_FALSE(ledger->exists(missing));

    CachedLedger const fresh(ledger, cache);
    EXPECT_EQ(fresh.exists(otherType), ledger->exists(otherType));
    EXPECT_EQ(fresh.exists(missing), ledger->exists(missing));

    // The same answer once the key's digest is in the view's map.
    CachedLedger const read(ledger, cache);
    ASSERT_TRUE(read.read(keylet::account(a.id())));
    EXPECT_EQ(read.exists(otherType), ledger->exists(otherType));
}

}  // namespace xrpl::test
