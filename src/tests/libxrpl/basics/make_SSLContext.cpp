#include <xrpl/basics/make_SSLContext.h>

#include <gtest/gtest.h>
#include <openssl/asn1.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/ssl.h>
#include <openssl/types.h>
#include <openssl/x509.h>

#include <ctime>
#include <memory>

namespace xrpl::test {

namespace {

constexpr auto kSecondsPerHour = 60L * 60L;
constexpr auto kSecondsPerDay = 24L * kSecondsPerHour;

/**
 * @brief Return the number of seconds from one time to another.
 *
 * @param from The start time. Null is the current time.
 * @param to The end time. Null is the current time.
 * @return The number of seconds, negative if `to` is before `from`.
 */
long
secondsBetween(ASN1_TIME const* from, ASN1_TIME const* to)
{
    int days = 0;
    int seconds = 0;
    EXPECT_EQ(ASN1_TIME_diff(&days, &seconds, from, to), 1);
    return (days * kSecondsPerDay) + seconds;
}

}  // namespace

/**
 * @brief The tests of the self-signed certificate of an anonymous TLS context.
 *
 * The peers do not verify this certificate, so a handshake test does not show a wrong key or a
 * wrong validity period.
 */
struct MakeSslContextTest : ::testing::Test
{
    std::shared_ptr<boost::asio::ssl::context> context = makeSslContext("");

    // The context owns the certificate.
    X509* certificate = SSL_CTX_get0_certificate(context->native_handle());
};

TEST_F(MakeSslContextTest, anonymous_certificate_has_a_2048_bit_rsa_key_with_exponent_65537)
{
    ASSERT_NE(certificate, nullptr);
    EVP_PKEY* const key = X509_get0_pubkey(certificate);
    ASSERT_NE(key, nullptr);
    EXPECT_EQ(EVP_PKEY_is_a(key, "RSA"), 1);
    EXPECT_EQ(EVP_PKEY_get_bits(key), 2048);

    BIGNUM* exponent = nullptr;
    ASSERT_EQ(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &exponent), 1);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> const owner(exponent, &BN_free);
    EXPECT_EQ(BN_is_word(exponent, 65537), 1);
}

TEST_F(MakeSslContextTest, anonymous_certificate_is_self_signed_with_sha256)
{
    ASSERT_NE(certificate, nullptr);
    EXPECT_EQ(X509_get_signature_nid(certificate), NID_sha256WithRSAEncryption);
    EXPECT_EQ(X509_verify(certificate, X509_get0_pubkey(certificate)), 1);
}

// The validity starts at midnight UTC, at least 25 hours before the certificate is made, so that
// it does not show when the server started. It ends two years after the certificate is made. The
// process makes the certificate one time, not more than one hour before this test.
TEST_F(MakeSslContextTest, anonymous_certificate_is_valid_from_the_day_before_for_two_years)
{
    ASSERT_NE(certificate, nullptr);
    ASN1_TIME const* const notBefore = X509_get0_notBefore(certificate);
    ASN1_TIME const* const notAfter = X509_get0_notAfter(certificate);

    std::tm start{};
    ASSERT_EQ(ASN1_TIME_to_tm(notBefore, &start), 1);
    EXPECT_EQ(start.tm_hour, 0);
    EXPECT_EQ(start.tm_min, 0);
    EXPECT_EQ(start.tm_sec, 0);

    auto const age = secondsBetween(notBefore, nullptr);
    EXPECT_GE(age, 25 * kSecondsPerHour);
    EXPECT_LE(age, 50 * kSecondsPerHour);

    auto const remaining = secondsBetween(nullptr, notAfter);
    EXPECT_LE(remaining, 2 * 365 * kSecondsPerDay);
    EXPECT_GE(remaining, (2 * 365 * kSecondsPerDay) - kSecondsPerHour);
}

}  // namespace xrpl::test
