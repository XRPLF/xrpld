#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Factory.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <latch>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace xrpl::test {

/**
 * @brief A node store backend type whose reads throw on demand.
 *
 * The object registers itself with the node store manager for its lifetime. A database made with
 * the type "ThrowingMemory" keeps its nodes in a memory backend. A read throws while the object
 * is armed, or when the key of the read is marked as bad, as a disk backend does on an I/O error.
 * Instead, a read can return a status, as a backend does that reports an error as a status.
 *
 * @note Declare the object before the database or Env that uses it, so that it outlives them.
 */
class ThrowingBackendFactory : public node_store::Factory
{
public:
    /**
     * @brief The message of the exception that a read throws.
     */
    static constexpr auto kReadError = "ThrowingBackendFactory: the read failed";

    /**
     * @brief A gate that holds one read until the test releases it.
     */
    class Gate
    {
    public:
        /**
         * @brief Signal that the read reached the backend, and wait for the release.
         */
        void
        hold();

        /**
         * @brief Wait for the read to reach the backend.
         *
         * @return Whether the read arrived. The wait has a time limit, so that a read that never
         * comes fails the test and does not hang it.
         */
        [[nodiscard]] bool
        waitForRead();

        /**
         * @brief Let the read go on.
         */
        void
        release()
        {
            released_.count_down();
        }

    private:
        static constexpr std::chrono::seconds kHangGuard{10};

        std::mutex mutex_;
        std::condition_variable arrived_;
        bool entered_ = false;
        std::latch released_{1};
    };

    /**
     * @brief Register the backend type with the node store manager.
     */
    ThrowingBackendFactory();

    /**
     * @brief Remove the backend type from the node store manager.
     */
    ~ThrowingBackendFactory() override;

    ThrowingBackendFactory(ThrowingBackendFactory const&) = delete;
    ThrowingBackendFactory&
    operator=(ThrowingBackendFactory const&) = delete;

    /**
     * @brief Get the backend type that selects this factory in the node database section.
     *
     * @return The type name.
     */
    [[nodiscard]] std::string
    getName() const override
    {
        return "ThrowingMemory";
    }

    /**
     * @brief Create a memory backend whose reads throw on demand.
     *
     * @param keyBytes The fixed number of bytes per key.
     * @param parameters The node database section.
     * @param burstSize The backend burst size in bytes.
     * @param scheduler The scheduler for backend tasks.
     * @param journal The destination for log output.
     * @return The backend.
     */
    std::unique_ptr<node_store::Backend>
    createInstance(
        std::size_t keyBytes,
        Section const& parameters,
        std::size_t burstSize,
        node_store::Scheduler& scheduler,
        beast::Journal journal) override;

    /**
     * @brief Set whether every read throws.
     *
     * @param armed True to make every read throw, false to make the reads work.
     */
    void
    arm(bool armed)
    {
        failure_ = armed ? Failure::StdException : Failure::None;
    }

    /**
     * @brief Make every read return a status, without an exception and without a node, as a
     * backend does that reports an error as a status.
     *
     * Call arm(false) to make the reads work again.
     *
     * @param status The status that every read returns.
     */
    void
    armStatus(node_store::Status status)
    {
        status_ = status;
        failure_ = Failure::Status;
    }

    /**
     * @brief Make every read throw a value that does not derive from std::exception.
     *
     * Call arm(false) to make the reads work again.
     */
    void
    armNotAnException()
    {
        failure_ = Failure::Other;
    }

    /**
     * @brief Make every read of one key throw, as a record that does not decode does.
     *
     * @param key The key of the bad record.
     */
    void
    markBad(UInt256 const& key);

    /**
     * @brief Make the next read wait at a gate for its release, and then throw.
     *
     * This does not depend on the armed state, and it applies to one read only.
     *
     * @param gate The gate, which must outlive the read.
     */
    void
    holdNextRead(Gate& gate)
    {
        gate_ = &gate;
    }

    /**
     * @brief Get the number of reads that threw.
     *
     * @return The number of reads.
     */
    [[nodiscard]] std::size_t
    thrown() const
    {
        return thrown_;
    }

private:
    /**
     * @brief A backend that forwards to another backend, except that a read can throw, return a
     * status, or wait at a gate first.
     */
    class Backend;

    enum class Failure { None, StdException, Other, Status };

    /**
     * @brief Get the way the read of one key fails.
     *
     * @param key The key of the read.
     * @return The failure that the read must show.
     */
    [[nodiscard]] Failure
    failureFor(UInt256 const& key) const;

    std::atomic<Failure> failure_{Failure::None};
    std::atomic<node_store::Status> status_{node_store::Status::Ok};
    std::atomic<std::size_t> thrown_{0};
    std::atomic<Gate*> gate_{nullptr};
    mutable std::mutex mutex_;
    std::set<UInt256> bad_;
};

}  // namespace xrpl::test
