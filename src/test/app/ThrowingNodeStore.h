#pragma once

#include <tests/libxrpl/helpers/ThrowingNodeStore.h>

#include <xrpld/core/Config.h>

#include <atomic>
#include <cstddef>
#include <format>
#include <memory>
#include <string>

namespace xrpl::test {

/**
 * @brief A throwing node store backend type that also builds Env configurations.
 *
 * An Env configured with makeConfig() keeps its nodes in a memory backend that no other object
 * shares, and every read of that backend throws while the object is armed, as a disk backend does
 * on an I/O error.
 *
 * @note Declare the object before the Env that uses it, so that it outlives the Env.
 */
class ThrowingNodeStore final : public ThrowingBackendFactory
{
public:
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

private:
    // The number of objects made so far, which gives each object its own path.
    static inline std::atomic<std::size_t> created{0};

    std::string const path_{std::format("ThrowingNodeStore-{}", created++)};
};

}  // namespace xrpl::test
