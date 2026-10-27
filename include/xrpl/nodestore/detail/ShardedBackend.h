#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace xrpl::node_store {

/**
 * Spreads objects over several backends of one type by the last byte of their key, each in
 * its own directory under one path.
 *
 * Each shard has its own write path (for NuDB its own insert lock and commit thread), and
 * storeBatch() writes the shards on parallel threads.
 */
class ShardedBackend : public Backend
{
public:
    /**
     * @param path The directory holding the shards' directories.
     * @param shards The backends, one per shard, each opened on shardPath(path, index).
     */
    ShardedBackend(std::string path, std::vector<std::unique_ptr<Backend>> shards);

    ~ShardedBackend() override;

    ShardedBackend(ShardedBackend const&) = delete;
    ShardedBackend&
    operator=(ShardedBackend const&) = delete;

    std::string
    getName() override;

    [[nodiscard]] std::optional<std::size_t>
    getBlockSize() const override;

    void
    open(bool createIfMissing) override;

    void
    open(bool createIfMissing, uint64_t appType, uint64_t uid, uint64_t salt) override;

    bool
    isOpen() override;

    void
    close() override;

    Status
    fetch(UInt256 const& hash, std::shared_ptr<NodeObject>* pObject) override;

    void
    store(std::shared_ptr<NodeObject> const& object) override;

    void
    storeBatch(Batch const& batch) override;

    void
    sync() override;

    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)> f) override;

    int
    getWriteLoad() override;

    void
    setDeletePath() override;

    void
    verify() override;

    [[nodiscard]] int
    fdRequired() const override;

    /**
     * The shard holding `key` among `shards`.
     */
    [[nodiscard]] static std::size_t
    shardOf(UInt256 const& key, std::size_t shards);

    /**
     * The directory of shard `index` under `path`.
     */
    [[nodiscard]] static std::string
    shardPath(std::string const& path, std::size_t index);

private:
    // Remove the shards' parent directory once setDeletePath() was called.
    void
    removeIfDeleted();

    std::string const path_;
    std::vector<std::unique_ptr<Backend>> shards_;
    std::atomic<bool> deletePath_{false};
};

}  // namespace xrpl::node_store
