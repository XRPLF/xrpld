#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace xrpl {

/**
 * Totals of the peer transaction receive path since the previous `take`.
 *
 * Every counter is a relaxed atomic, so the peer I/O threads and the job queue threads that add
 * to them take no lock. Times are kept in nanoseconds and reported in microseconds.
 */
class PeerTxStats
{
public:
    using Clock = std::chrono::steady_clock;

    /**
     * Counters of `PeerImp::handleTransaction`, added on the peer I/O threads.
     */
    enum class Receive : std::uint8_t {
        Msgs,      ///< transaction messages handled
        Bytes,     ///< protobuf size of those messages
        Handle,    ///< time in handleTransaction
        Parse,     ///< time to deserialize the STTx and compute its ID
        Route,     ///< time in HashRouter::shouldProcess
        Dup,       ///< copies dropped by HashRouter::shouldProcess as already seen
        DupTime,   ///< handleTransaction time of those copies
        Queued,    ///< copies queued for checkTransaction
        Unqueued,  ///< new copies not queued: not synced, or the job or check queue is full
        Size
    };

    /**
     * Counters of `PeerImp::checkTransaction`, added on the job queue threads.
     */
    enum class Check : std::uint8_t {
        Checked,    ///< checkTransaction calls
        Wait,       ///< time from queueing to the check starting
        Sigs,       ///< checkValidity calls
        Sig,        ///< time in checkValidity
        Local,      ///< time in the other checks of transactions passed to processTransaction
        Process,    ///< time in NetworkOPs::processTransaction
        CheckTime,  ///< time in checkTransaction
        Size
    };

    /**
     * @return The nanoseconds in `d`, or 0 for a negative duration.
     */
    static std::uint64_t
    nanos(Clock::duration d) noexcept
    {
        auto const ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
        return ns > 0 ? static_cast<std::uint64_t>(ns) : 0;
    }

    void
    add(Receive field, std::uint64_t value) noexcept
    {
        receive_[index(field)].fetch_add(value, std::memory_order_relaxed);
    }

    void
    add(Check field, std::uint64_t value) noexcept
    {
        check_[index(field)].fetch_add(value, std::memory_order_relaxed);
    }

    /**
     * Adds the time since `start` to a time field.
     *
     * @return The nanoseconds added.
     */
    template <class Field>
    std::uint64_t
    addSince(Field field, Clock::time_point start) noexcept
    {
        auto const ns = nanos(Clock::now() - start);
        add(field, ns);
        return ns;
    }

    /**
     * Reads and resets every counter.
     *
     * @return `key=value` pairs separated by spaces, times in microseconds as `*_us` keys.
     */
    std::string
    take()
    {
        std::string out;
        auto const append = [&out](std::string_view key, std::atomic<std::uint64_t>& counter) {
            auto value = counter.exchange(0, std::memory_order_relaxed);
            if (key.ends_with("_us"))
                value /= 1000;
            if (!out.empty())
                out += ' ';
            out.append(key).append(1, '=').append(std::to_string(value));
        };
        for (std::size_t i = 0; i < receive_.size(); ++i)
            append(kReceiveKeys[i], receive_[i]);
        for (std::size_t i = 0; i < check_.size(); ++i)
            append(kCheckKeys[i], check_[i]);
        return out;
    }

private:
    static constexpr auto kReceiveSize = static_cast<std::size_t>(Receive::Size);
    static constexpr auto kCheckSize = static_cast<std::size_t>(Check::Size);

    template <class Field>
    static constexpr std::size_t
    index(Field field) noexcept
    {
        return static_cast<std::size_t>(field);
    }

    static constexpr std::array<std::string_view, kReceiveSize> kReceiveKeys{
        "msgs",
        "bytes",
        "handle_us",
        "parse_us",
        "route_us",
        "dup",
        "dup_us",
        "queued",
        "unqueued"};

    static constexpr std::array<std::string_view, kCheckSize>
        kCheckKeys{"checked", "wait_us", "sigs", "sig_us", "local_us", "process_us", "check_us"};

    // Receive and check counters on separate cache lines, so I/O and job threads do not contend.
    alignas(64) std::array<std::atomic<std::uint64_t>, kReceiveSize> receive_{};
    alignas(64) std::array<std::atomic<std::uint64_t>, kCheckSize> check_{};
};

}  // namespace xrpl
