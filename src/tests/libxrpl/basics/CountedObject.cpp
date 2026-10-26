#include <xrpl/basics/CountedObject.h>

#include <xrpl/beast/type_name.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

namespace xrpl::tests {

namespace {

class Counted : public CountedObject<Counted>
{
};

int
countOfCounted()
{
    auto const name = beast::typeName<Counted>();
    for (auto const& [n, count] : CountedObjects::getInstance().getCounts(0))
    {
        if (n == name)
            return count;
    }
    return 0;
}

}  // namespace

// Objects made on some threads and destroyed on others leave the count exact.
TEST(CountedObject, count_is_exact_across_threads)
{
    auto const before = countOfCounted();
    static constexpr std::size_t kThreads = 24;
    static constexpr std::size_t kPerThread = 5'000;

    std::vector<std::vector<std::unique_ptr<Counted>>> made(kThreads);
    {
        std::vector<std::thread> makers;
        makers.reserve(kThreads);
        makers.reserve(made.size());
        for (auto& objects : made)
        {
            makers.emplace_back([&objects] {
                for (std::size_t i = 0; i < kPerThread; ++i)
                    objects.push_back(std::make_unique<Counted>());
            });
        }
        for (auto& t : makers)
            t.join();
    }
    EXPECT_EQ(countOfCounted(), before + static_cast<int>(kThreads * kPerThread));

    // Each thread destroys the objects another thread made.
    {
        std::vector<std::thread> destroyers;
        destroyers.reserve(kThreads);
        destroyers.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t)
        {
            destroyers.emplace_back([&made, t] { made[(t + 1) % kThreads].clear(); });
        }
        for (auto& t : destroyers)
            t.join();
    }
    EXPECT_EQ(countOfCounted(), before);
}

}  // namespace xrpl::tests
