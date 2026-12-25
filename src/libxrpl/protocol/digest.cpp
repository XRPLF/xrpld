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
#include <utility>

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
 * @brief True if hashers give their contexts to a per-thread cache.
 *
 * The contexts of two threads must not share a cache line, because each hash writes to its
 * context. The glibc allocator gives each thread its own arena, so the contexts are apart. On
 * macOS, the contexts of threads that start together are 48 bytes apart in the allocator, and the
 * cache is slower than a new context for each hash when 8 or more threads hash at the same time.
 * No other platform was measured, so the cache is on only on Linux.
 */
#ifdef __linux__
constexpr bool kCacheContexts = true;
#else
constexpr bool kCacheContexts = false;
#endif

/**
 * @brief The cached context of one algorithm for the current thread.
 *
 * The type is trivially destructible, so it stays usable while the thread exits. The guard frees
 * the context at thread exit and closes the cache. A hasher that ends later (for example, in the
 * destructor of another thread-local object) frees its context.
 */
struct CtxCache
{
    EVP_MD_CTX* slot{nullptr};
    bool closed{false};
};

/**
 * @brief Free the context of a cache and close the cache when the thread exits.
 *
 * This is the only object of the cache with a destructor.
 */
struct CtxCacheGuard
{
    CtxCache& cache;

    /**
     * @brief Free the cached context and close the cache.
     */
    ~CtxCacheGuard()
    {
        EVP_MD_CTX_free(cache.slot);
        cache.slot = nullptr;
        cache.closed = true;
    }
};

/**
 * @brief The cache of the current thread for one algorithm.
 *
 * The cache is constant-initialized and trivially destructible, so no flow of control passes
 * through a definition of an object that was destroyed.
 */
template <detail::EvpMdCtxDeleter::Cache Cache>
constinit thread_local CtxCache gThreadCache{};

/**
 * @brief Return the cache of the current thread for one algorithm.
 *
 * @tparam Cache The algorithm of the cache.
 * @return The cache. The first call in a thread registers the thread-exit cleanup. After the
 *         cleanup ran, the cache is closed and the function returns before the definition of the
 *         guard, so the destroyed guard is never reached again.
 */
template <detail::EvpMdCtxDeleter::Cache Cache>
CtxCache&
threadCache() noexcept
{
    CtxCache& cache = gThreadCache<Cache>;
    if (!cache.closed)
    {
        thread_local CtxCacheGuard const kGuard{cache};
        static_cast<void>(&kGuard);
    }
    return cache;
}

/**
 * @brief Make a digest context and start a new message.
 *
 * A context from the cache of the current thread is started again, which resets its state.
 *
 * @tparam Cache The cache of the algorithm, or None to take a new context.
 * @param algorithm The digest algorithm.
 * @return The context. Its deleter gives the context back to the cache.
 * @throws std::bad_alloc If memory ran out. EVP_MD_CTX_new returns null only for that reason, and
 *         OpenSSL raises ERR_R_MALLOC_FAILURE when the context of the algorithm cannot be made.
 */
template <detail::EvpMdCtxDeleter::Cache Cache>
detail::EvpMdCtxPtr
startDigest(EVP_MD const* algorithm)
{
    constexpr auto kCache = kCacheContexts ? Cache : detail::EvpMdCtxDeleter::Cache::None;
    EVP_MD_CTX* raw = nullptr;
    if constexpr (kCache != detail::EvpMdCtxDeleter::Cache::None)
    {
        CtxCache& cache = threadCache<kCache>();
        raw = std::exchange(cache.slot, nullptr);
    }
    detail::EvpMdCtxPtr ctx(raw != nullptr ? raw : EVP_MD_CTX_new(), {kCache});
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
    if (ctx == nullptr)
        return;
    CtxCache* target = nullptr;
    switch (cache)
    {
        case Cache::Sha256:
            target = &threadCache<Cache::Sha256>();
            break;
        case Cache::Sha512:
            target = &threadCache<Cache::Sha512>();
            break;
        case Cache::Ripemd160:
            target = &threadCache<Cache::Ripemd160>();
            break;
        case Cache::None:
            break;
    }
    if (target != nullptr && !target->closed && target->slot == nullptr)
    {
        target->slot = ctx;
    }
    else
    {
        EVP_MD_CTX_free(ctx);
    }
}

Sha512Hasher::Sha512Hasher() : Sha512Hasher(SecureHashing::No)
{
}

Sha512Hasher::Sha512Hasher(SecureHashing secure)
    : ctx_(
          secure == SecureHashing::Yes
              ? startDigest<detail::EvpMdCtxDeleter::Cache::None>(sha512Algorithm())
              : startDigest<detail::EvpMdCtxDeleter::Cache::Sha512>(sha512Algorithm()))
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

Sha256Hasher::Sha256Hasher()
    : ctx_(startDigest<detail::EvpMdCtxDeleter::Cache::Sha256>(sha256Algorithm()))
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

Ripemd160Hasher::Ripemd160Hasher()
    : ctx_(startDigest<detail::EvpMdCtxDeleter::Cache::Ripemd160>(ripemd160Algorithm()))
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
