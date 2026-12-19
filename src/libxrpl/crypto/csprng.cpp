#include <xrpl/crypto/csprng.h>

#include <xrpl/basics/contract.h>

#include <openssl/rand.h>

#include <array>
#include <cstddef>
#include <random>
#include <stdexcept>

// The engine has no lock of its own. It relies on the locks and the generator
// per thread of OpenSSL, which exist only with thread support.
#ifndef OPENSSL_THREADS
#error "CsprngEngine requires an OpenSSL with thread support."
#endif

namespace xrpl {

CsprngEngine::CsprngEngine()
{
    // This is not strictly necessary
    if (RAND_poll() != 1)
        Throw<std::runtime_error>("CSPRNG: Initial polling failed");
}

// The function stays a member, so that each caller constructs the engine first.
void
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
CsprngEngine::mixEntropy(void* buffer, std::size_t count)
{
    std::array<std::random_device::result_type, 128> entropy{};

    {
        // On every platform we support, std::random_device
        // is non-deterministic and should provide some good
        // quality entropy.
        std::random_device rd;

        for (auto& e : entropy)
            e = rd();
    }

    // We add data to the pool, but we conservatively assume that
    // it contributes no actual entropy. OpenSSL locks the shared generator
    // that receives the data.
    RAND_add(entropy.data(), entropy.size() * sizeof(std::random_device::result_type), 0);

    if (buffer != nullptr && count != 0)
        RAND_add(buffer, count, 0);
}

void
CsprngEngine::operator()(void* ptr, std::size_t count)
{
    // RAND_bytes is thread-safe, because each thread has its own generator.
    auto const result = RAND_bytes(reinterpret_cast<unsigned char*>(ptr), count);

    if (result != 1)
        Throw<std::runtime_error>("CSPRNG: Insufficient entropy");
}

CsprngEngine::ResultType
CsprngEngine::operator()()
{
    result_type ret = 0;
    (*this)(&ret, sizeof(result_type));
    return ret;
}

CsprngEngine&
cryptoPrng()
{
    static CsprngEngine kEngine;
    return kEngine;
}

}  // namespace xrpl
