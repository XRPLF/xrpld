#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/pay.h>

#include <xrpld/app/consensus/RCLConsensus.h>
#include <xrpld/app/main/Application.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapMissingNode.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <vector>

namespace xrpl::test {

class RCLConsensus_test : public beast::unit_test::Suite
{
    void
    testInitialPositionByAge()
    {
        testcase("the initial position holds only transactions first seen minAge before close");
        using namespace std::chrono_literals;
        jtx::Env env(*this);
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        jtx::Account const carol{"carol"};
        env.fund(jtx::XRP(10'000), alice, bob, carol);
        env.close();

        env(jtx::pay(alice, bob, jtx::XRP(1)));
        env(jtx::pay(bob, carol, jtx::XRP(1)));
        env(jtx::pay(carol, alice, jtx::XRP(1)));
        OpenView view(*env.current());
        std::vector<uint256> ids;
        view.visitTxs([&](uint256 const& key, Slice, TxSeenTime) { ids.push_back(key); });
        BEAST_EXPECT(ids.size() == 3);

        auto const close = std::chrono::system_clock::now();
        view.keepTxSeen(ids[0], close - 2s);
        auto const minAge = ConsensusParms{}.txMinAgeAtClose;

        auto const makeSet = [&] {
            auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, env.app().getNodeFamily());
            set->setUnbacked();
            return set;
        };
        auto const keys = [](SHAMap const& set) {
            std::vector<uint256> out;
            set.visitLeaves([&](auto const& item) { out.push_back(item->key()); });
            return out;
        };

        auto set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close, minAge) == 2);
        BEAST_EXPECT(keys(*set) == std::vector<uint256>{ids[0]});
        // The item is the transaction's serialized form, as peers hash it.
        auto const item = set->peekItem(ids[0]);
        auto const [tx, meta] = view.txRead(ids[0]);
        Serializer s;
        tx->add(s);
        BEAST_EXPECT(item && item->slice() == s.slice());

        set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close + minAge + 1s, minAge) == 0);
        BEAST_EXPECT(keys(*set).size() == 3);

        set = makeSet();
        BEAST_EXPECT(addInitialPositionTxs(view, *set, close, 0ms) == 0);
        BEAST_EXPECT(keys(*set).size() == 3);
    }

public:
    void
    run() override
    {
        testInitialPositionByAge();
    }
};

BEAST_DEFINE_TESTSUITE(RCLConsensus, consensus, xrpl);

}  // namespace xrpl::test
