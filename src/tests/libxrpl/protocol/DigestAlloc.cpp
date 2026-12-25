#include <tests/libxrpl/helpers/OpenSslAllocCounter.h>

#include <xrpl/protocol/digest.h>

#include <gtest/gtest.h>
#include <openssl/err.h>

#include <new>

using namespace xrpl;

namespace {

/**
 * @brief The tests that make OpenSSL allocations fail.
 *
 * On Linux with a static libxrpl, the tests fail if the counter is not installed. Other platforms
 * and a build with a shared libxrpl have no counter, so the tests skip there.
 */
struct DigestAllocTest : ::testing::Test
{
    /**
     * @brief Check that the counter is installed, or skip the test in a build without one.
     */
    void
    SetUp() override
    {
#if defined(__linux__) && !defined(XRPL_TESTS_SHARED_LIBXRPL)
        ASSERT_TRUE(test::allocCounterInstalled());
#else
        GTEST_SKIP() << "OpenSSL allocations are counted and failed only on Linux with a static "
                        "libxrpl.";
#endif
    }
};

}  // namespace

// The first allocation of a hasher is its context, in EVP_MD_CTX_new.
TEST_F(DigestAllocTest, a_hasher_throws_bad_alloc_if_the_context_cannot_be_made)
{
    // Fetch the algorithm, so that the first allocation of the hasher is its context.
    static_cast<void>(sha512HalfS(0));
    {
        test::ScopedAllocFailure const fail(0);
        EXPECT_THROW(Sha512HalfHasherS{}, std::bad_alloc);
    }
    EXPECT_EQ(ERR_peek_error(), 0u);
    EXPECT_EQ(sha512HalfS(1), sha512Half(1));
}

// EVP_MD_CTX_new makes the first allocation. The second allocation is the context of the
// algorithm in EVP_DigestInit_ex2.
TEST_F(DigestAllocTest, a_hasher_throws_bad_alloc_if_the_algorithm_context_cannot_be_made)
{
    // Fetch the algorithm, so that the first allocation of the hasher is its context.
    static_cast<void>(sha512HalfS(0));
    {
        test::ScopedAllocFailure const fail(1);
        EXPECT_THROW(Sha512HalfHasherS{}, std::bad_alloc);
    }
    EXPECT_EQ(ERR_peek_error(), 0u);
    EXPECT_EQ(sha512HalfS(1), sha512Half(1));
}
