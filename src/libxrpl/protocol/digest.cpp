#include <xrpl/protocol/digest.h>

#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>

#include <cstddef>
#include <format>
#include <new>
#include <string>

namespace xrpl {

namespace {

/**
 * @brief The errors in the OpenSSL error queue of the calling thread.
 */
struct OpenSslErrors
{
    /**
     * The text of all errors, in the order they were raised, or an empty string if none.
     */
    std::string text;

    /**
     * True if one of the errors says that a memory allocation failed.
     */
    bool outOfMemory = false;
};

/**
 * @brief Remove all errors from the OpenSSL error queue of the calling thread.
 *
 * @return The text of the errors and whether one of them is an allocation failure.
 */
OpenSslErrors
drainOpenSslErrors()
{
    OpenSslErrors errors;
    while (auto const code = ERR_get_error())
    {
        if (ERR_GET_REASON(code) == ERR_R_MALLOC_FAILURE)
            errors.outOfMemory = true;
        char buffer[256];
        ERR_error_string_n(code, buffer, sizeof(buffer));
        if (!errors.text.empty())
            errors.text += ", ";
        errors.text += buffer;
    }
    return errors;
}

/**
 * @brief Stop the process with logicError, with the OpenSSL errors in the message.
 *
 * @param what The message, without the OpenSSL errors.
 * @param errors The OpenSSL errors. By default, the errors that are in the queue now.
 */
[[noreturn]] void
failWithOpenSslErrors(std::string const& what, OpenSslErrors const& errors = drainOpenSslErrors())
{
    logicError(errors.text.empty() ? what : std::format("{}: {}", what, errors.text));
}

/**
 * @brief Fetch a digest algorithm from OpenSSL.
 *
 * @param name The OpenSSL name of the digest.
 * @return The algorithm. It is never freed, so that a hasher can also run during static
 *         destruction.
 * @throws std::bad_alloc If memory ran out.
 */
EVP_MD const*
fetchDigest(char const* name)
{
    EVP_MD const* const md = EVP_MD_fetch(nullptr, name, nullptr);
    // The first fetch runs before any test can make OpenSSL allocations fail.
    // LCOV_EXCL_START
    if (md == nullptr)
    {
        auto const errors = drainOpenSslErrors();
        if (errors.outOfMemory)
            throw std::bad_alloc();
        failWithOpenSslErrors(
            std::format(
                "Cannot fetch the OpenSSL digest {}. The OpenSSL configuration (OPENSSL_CONF) "
                "or the OpenSSL providers may be the cause",
                name),
            errors);
    }
    // LCOV_EXCL_STOP
    return md;
}

/**
 * @brief Return the SHA-256 algorithm, fetched once.
 *
 * @return The algorithm.
 * @throws std::bad_alloc If the first fetch ran out of memory.
 */
EVP_MD const*
sha256Algorithm()
{
    static EVP_MD const* const kAlgorithm = fetchDigest(OSSL_DIGEST_NAME_SHA2_256);
    return kAlgorithm;
}

/**
 * @brief Return the SHA-512 algorithm, fetched once.
 *
 * @return The algorithm.
 * @throws std::bad_alloc If the first fetch ran out of memory.
 */
EVP_MD const*
sha512Algorithm()
{
    static EVP_MD const* const kAlgorithm = fetchDigest(OSSL_DIGEST_NAME_SHA2_512);
    return kAlgorithm;
}

/**
 * @brief Return the RIPEMD-160 algorithm, fetched once.
 *
 * @return The algorithm.
 * @throws std::bad_alloc If the first fetch ran out of memory.
 */
EVP_MD const*
ripemd160Algorithm()
{
    static EVP_MD const* const kAlgorithm = fetchDigest(OSSL_DIGEST_NAME_RIPEMD160);
    return kAlgorithm;
}

/**
 * @brief Make a digest context and start a new message.
 *
 * @param algorithm The digest algorithm.
 * @return The context.
 * @throws std::bad_alloc If memory ran out. EVP_MD_CTX_new returns null only for that reason, and
 *         OpenSSL raises ERR_R_MALLOC_FAILURE when the context of the algorithm cannot be made.
 */
detail::EvpMdCtxPtr
startDigest(EVP_MD const* algorithm)
{
    detail::EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (ctx == nullptr)
    {
        // Clear the queued allocation error, so that later OpenSSL calls in this thread do not
        // report it.
        static_cast<void>(drainOpenSslErrors());
        throw std::bad_alloc();
    }
    if (EVP_DigestInit_ex2(ctx.get(), algorithm, nullptr) != 1)
    {
        auto const errors = drainOpenSslErrors();
        if (errors.outOfMemory)
            throw std::bad_alloc();
        failWithOpenSslErrors("EVP_DigestInit_ex2 failed", errors);  // LCOV_EXCL_LINE
    }
    return ctx;
}

/**
 * @brief Append bytes to the message of a digest context.
 *
 * @param ctx The context of a hasher that is not finished and not moved from.
 * @param data The bytes to append. May be null if size is zero.
 * @param size The number of bytes to append.
 */
void
appendToDigest(detail::EvpMdCtxPtr const& ctx, void const* data, std::size_t size) noexcept
{
    XRPL_ASSERT(ctx != nullptr, "xrpl::appendToDigest : hasher has a context");
    if (EVP_DigestUpdate(ctx.get(), data, size) != 1)
        failWithOpenSslErrors("EVP_DigestUpdate failed");  // LCOV_EXCL_LINE
}

/**
 * @brief Finish the message of a digest context and return its digest.
 *
 * @tparam Digest The array type for the digest of the algorithm that the context was started with.
 * @param ctx The context of a hasher that is not finished and not moved from.
 * @return The digest.
 */
template <class Digest>
Digest
finishDigest(detail::EvpMdCtxPtr const& ctx) noexcept
{
    XRPL_ASSERT(ctx != nullptr, "xrpl::finishDigest : hasher has a context");
    Digest digest{};
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), nullptr) != 1)
        failWithOpenSslErrors("EVP_DigestFinal_ex failed");  // LCOV_EXCL_LINE
    return digest;
}

}  // namespace

void
detail::EvpMdCtxDeleter::operator()(EVP_MD_CTX* ctx) const noexcept
{
    EVP_MD_CTX_free(ctx);
}

Sha512Hasher::Sha512Hasher() : ctx_(startDigest(sha512Algorithm()))
{
}

void
Sha512Hasher::operator()(void const* data, std::size_t size) noexcept
{
    appendToDigest(ctx_, data, size);
}

Sha512Hasher::
operator ResultType() noexcept
{
    return finishDigest<ResultType>(ctx_);
}

Sha256Hasher::Sha256Hasher() : ctx_(startDigest(sha256Algorithm()))
{
}

void
Sha256Hasher::operator()(void const* data, std::size_t size) noexcept
{
    appendToDigest(ctx_, data, size);
}

Sha256Hasher::
operator ResultType() noexcept
{
    return finishDigest<ResultType>(ctx_);
}

Ripemd160Hasher::Ripemd160Hasher() : ctx_(startDigest(ripemd160Algorithm()))
{
}

void
Ripemd160Hasher::operator()(void const* data, std::size_t size) noexcept
{
    appendToDigest(ctx_, data, size);
}

Ripemd160Hasher::
operator ResultType() noexcept
{
    return finishDigest<ResultType>(ctx_);
}

RipeshaHasher::
operator ResultType() noexcept
{
    auto const d0 = Sha256Hasher::ResultType(h_);
    ripemd_(d0.data(), d0.size());
    return Ripemd160Hasher::ResultType(ripemd_);
}

}  // namespace xrpl
