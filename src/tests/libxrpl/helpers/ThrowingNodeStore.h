#pragma once

#include <xrpl/basics/Mutex.hpp>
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
#include <set>
#include <string>
#include <variant>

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
        // The factory sets what the held read does, and its backend holds the read.
        friend class ThrowingBackendFactory;

        /**
         * @brief What the held read does after the release.
         */
        enum class AfterRelease {
            // The read goes on as a read that no gate held.
            Continue,
            // The read throws a std::runtime_error with the text kReadError.
            Throw,
        };

        static constexpr std::chrono::seconds kHangGuard{10};

        // Whether the read reached the backend.
        Mutex<bool> entered_;
        std::condition_variable arrived_;
        std::latch released_{1};
        // Written before the backend can see the gate, and not changed while it can.
        AfterRelease afterRelease_{AfterRelease::Continue};

        /**
         * @brief Signal that the read reached the backend, and wait for the release.
         *
         * @return What the read does now.
         */
        [[nodiscard]] AfterRelease
        hold();

    public:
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
    };

    /**
     * @brief What a read does.
     */
    enum class Failure {
        // The read works.
        None,
        // The read throws a std::runtime_error with the text kReadError.
        StdException,
        // The read throws a value that does not derive from std::exception.
        Other,
    };

private:
    /**
     * @brief A backend that forwards to another backend, except that a read can throw, return a
     * status, or wait at a gate first.
     */
    class Backend;

    /**
     * @brief What a read does: a value of Failure, or the status that the read returns with no
     * node.
     */
    using Outcome = std::variant<Failure, node_store::Status>;

    // One atomic value holds the full state, so that a read never sees a part of an update.
    std::atomic<Outcome> outcome_{Failure::None};
    std::atomic<std::size_t> throwCount_{0};
    std::atomic<Gate*> gate_{nullptr};
    Mutex<std::set<UInt256>> bad_;

public:
    /**
     * @brief Remove the backend type from the node store manager.
     */
    ~ThrowingBackendFactory() override;

    /**
     * @brief Register the backend type with the node store manager.
     */
    ThrowingBackendFactory();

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
     * @brief Set what every read does from now on.
     *
     * @param failure What every read does.
     */
    void
    arm(Failure failure)
    {
        outcome_ = failure;
    }

    /**
     * @brief Make every read return a status, without an exception and without a node, as a
     * backend does that reports an error as a status.
     *
     * Call arm(Failure::None) to make the reads work again.
     *
     * @param status The status that every read returns. Status::Ok is not an error, so it throws
     * a std::logic_error.
     */
    void
    armStatus(node_store::Status status);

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
    holdNextReadThenThrow(Gate& gate)
    {
        holdNextRead(gate, Gate::AfterRelease::Throw);
    }

    /**
     * @brief Make the next read wait at a gate for its release, and then go on as a read that no
     * gate held.
     *
     * The read then does what the armed state and the bad keys say. This applies to one read
     * only.
     *
     * @param gate The gate, which must outlive the read.
     */
    void
    holdNextReadThenContinue(Gate& gate)
    {
        holdNextRead(gate, Gate::AfterRelease::Continue);
    }

    /**
     * @brief Get the number of reads that threw.
     *
     * @return The number of reads.
     */
    [[nodiscard]] std::size_t
    throwCount() const
    {
        return throwCount_;
    }

private:
    /**
     * @brief Make the next read wait at a gate for its release.
     *
     * @param gate The gate, which must outlive the read.
     * @param afterRelease What the read does after the release.
     */
    void
    holdNextRead(Gate& gate, Gate::AfterRelease afterRelease);

    /**
     * @brief Get what the read of one key does.
     *
     * @param key The key of the read.
     * @return The armed state, or a std::exception failure when the reads work and the key is
     * marked as bad.
     */
    [[nodiscard]] Outcome
    getOutcome(UInt256 const& key) const;
};

}  // namespace xrpl::test
