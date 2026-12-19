#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>

namespace xrpl {

/**
 * @brief A cryptographically secure random number engine that uses the OpenSSL random generator.
 *
 * The engine is thread-safe. OpenSSL with thread support gives each thread its own generator, so
 * the engine serializes the generation of random data with a lock only when OpenSSL has no thread
 * support.
 *
 * Meets the requirements of UniformRandomNumberEngine.
 */
class CsprngEngine
{
private:
    std::mutex mutex_;

public:
    using ResultType = std::uint64_t;

    // Required by UniformRandomBitGenerator.
    // NOLINTNEXTLINE(readability-identifier-naming)
    using result_type = ResultType;

    CsprngEngine(CsprngEngine const&) = delete;
    CsprngEngine&
    operator=(CsprngEngine const&) = delete;

    CsprngEngine(CsprngEngine&&) = delete;
    CsprngEngine&
    operator=(CsprngEngine&&) = delete;

    /**
     * @brief Construct the engine and seed the OpenSSL random generator.
     *
     * @throws std::runtime_error If the poll of the entropy sources fails.
     */
    CsprngEngine();

    /**
     * @brief Destroy the engine.
     */
    ~CsprngEngine();

    /**
     * @brief Mix data from std::random_device, and optionally from the caller, into the OpenSSL
     * random generator.
     *
     * The engine counts none of the data as entropy.
     *
     * @param buffer Optional data of the caller to also mix in.
     * @param count The size of the data of the caller, in bytes.
     */
    void
    mixEntropy(void* buffer = nullptr, std::size_t count = 0);

    /**
     * @brief Generate a random integer.
     *
     * @return A random integer between min() and max(), inclusive.
     * @throws std::runtime_error If OpenSSL cannot generate the random data.
     */
    result_type
    operator()();

    /**
     * @brief Fill a buffer with the requested amount of random data.
     *
     * @param ptr The buffer to fill.
     * @param count The number of bytes to write to the buffer.
     * @throws std::runtime_error If OpenSSL cannot generate the random data.
     */
    void
    operator()(void* ptr, std::size_t count);

    /**
     * @brief Get the smallest value that the engine can return.
     *
     * @return The smallest value that the engine can return.
     */
    static constexpr result_type
    min()
    {
        return std::numeric_limits<result_type>::min();
    }

    /**
     * @brief Get the largest value that the engine can return.
     *
     * @return The largest value that the engine can return.
     */
    static constexpr result_type
    max()
    {
        return std::numeric_limits<result_type>::max();
    }
};

/**
 * @brief Get the default cryptographically secure random number engine.
 *
 * Use this engine for random numbers or data that are used for encryption or passed into
 * cryptographic routines.
 *
 * @return The engine, which all threads share.
 */
CsprngEngine&
cryptoPrng();

}  // namespace xrpl
