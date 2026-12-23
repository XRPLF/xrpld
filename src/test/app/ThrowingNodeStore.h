#pragma once

#include <xrpld/core/Config.h>

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Factory.h>
#include <xrpl/nodestore/Scheduler.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <format>
#include <latch>
#include <memory>
#include <mutex>
#include <string>

namespace xrpl::test {

/**
 * @brief A node store backend type whose reads throw on demand.
 *
 * The object registers itself with the node store manager for its lifetime. An Env configured
 * with makeConfig() keeps its nodes in a memory backend that no other object shares, and every read
 * of that backend throws while the object is armed, as a disk backend does on an I/O error.
 *
 * @note Declare the object before the Env that uses it, so that it outlives the Env.
 */
class ThrowingNodeStore final : public node_store::Factory
{
public:
    /**
     * @brief The message of the exception that a read throws.
     */
    static constexpr auto kReadError = "ThrowingNodeStore: the read failed";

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
    ThrowingNodeStore();

    /**
     * @brief Remove the backend type from the node store manager.
     */
    ~ThrowingNodeStore() override;

    ThrowingNodeStore(ThrowingNodeStore const&) = delete;
    ThrowingNodeStore&
    operator=(ThrowingNodeStore const&) = delete;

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
     * @brief Create a memory backend whose reads throw while this object is armed.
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
     * @brief Make the configuration of an Env that keeps its nodes in a backend of this type.
     *
     * The memory backend keeps one table for each path for the life of the process. The path is
     * unique for this object, so the Env starts with an empty table.
     *
     * The cache age of the node database is zero, so that a sweep drops every cached object that
     * nothing else holds, and a later read of that object reaches the backend.
     *
     * @return The default Env configuration with the node database changed.
     */
    [[nodiscard]] std::unique_ptr<Config>
    makeConfig() const;

    /**
     * @brief Set whether the reads throw.
     *
     * @param armed True to make every read throw, false to make the reads work.
     */
    void
    arm(bool armed)
    {
        failure_ = armed ? Failure::StdException : Failure::None;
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
     * @brief A backend that forwards to another backend, except that a read throws while the
     * factory is armed, or after a gate held it.
     */
    class Backend;

    enum class Failure { None, StdException, Other };

    // The number of objects made so far, which gives each object its own path.
    static inline std::atomic<std::size_t> created{0};

    std::string const path_{std::format("ThrowingNodeStore-{}", created++)};
    std::atomic<Failure> failure_{Failure::None};
    std::atomic<std::size_t> thrown_{0};
    std::atomic<Gate*> gate_{nullptr};
};

}  // namespace xrpl::test
