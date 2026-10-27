#include <xrpl/nodestore/detail/ShardedBackend.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::node_store {

ShardedBackend::ShardedBackend(std::string path, std::vector<std::unique_ptr<Backend>> shards)
    : path_(std::move(path)), shards_(std::move(shards))
{
}

ShardedBackend::~ShardedBackend()
{
    // Each shard closes itself on destruction without throwing.
    shards_.clear();
    removeIfDeleted();
}

std::string
ShardedBackend::getName()
{
    return path_;
}

std::optional<std::size_t>
ShardedBackend::getBlockSize() const
{
    return shards_.front()->getBlockSize();
}

void
ShardedBackend::open(bool createIfMissing)
{
    for (auto const& shard : shards_)
        shard->open(createIfMissing);
}

void
ShardedBackend::open(bool createIfMissing, uint64_t appType, uint64_t uid, uint64_t salt)
{
    for (auto const& shard : shards_)
        shard->open(createIfMissing, appType, uid, salt);
}

bool
ShardedBackend::isOpen()
{
    return shards_.front()->isOpen();
}

void
ShardedBackend::close()
{
    for (auto const& shard : shards_)
        shard->close();
    removeIfDeleted();
}

void
ShardedBackend::removeIfDeleted()
{
    if (deletePath_.exchange(false))
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
}

Status
ShardedBackend::fetch(UInt256 const& hash, std::shared_ptr<NodeObject>* pObject)
{
    return shards_[shardOf(hash, shards_.size())]->fetch(hash, pObject);
}

void
ShardedBackend::store(std::shared_ptr<NodeObject> const& object)
{
    shards_[shardOf(object->getHash(), shards_.size())]->store(object);
}

void
ShardedBackend::storeBatch(Batch const& batch)
{
    std::vector<Batch> parts(shards_.size());
    for (auto& part : parts)
        part.reserve((batch.size() / shards_.size()) + 1);
    for (auto const& object : batch)
        parts[shardOf(object->getHash(), shards_.size())].push_back(object);

    // One thread per shard beyond the first, which the caller writes.
    std::vector<std::exception_ptr> errors(shards_.size());
    auto write = [&](std::size_t i) {
        try
        {
            if (!parts[i].empty())
                shards_[i]->storeBatch(parts[i]);
        }
        catch (...)
        {
            errors[i] = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> threads;
        threads.reserve(shards_.size() - 1);
        for (std::size_t i = 1; i < shards_.size(); ++i)
            threads.emplace_back(write, i);
        write(0);
    }
    for (auto const& error : errors)
    {
        if (error)
            std::rethrow_exception(error);
    }
}

void
ShardedBackend::sync()
{
    for (auto const& shard : shards_)
        shard->sync();
}

void
ShardedBackend::forEach(std::function<void(std::shared_ptr<NodeObject>)> f)
{
    for (auto const& shard : shards_)
        shard->forEach(f);
}

int
ShardedBackend::getWriteLoad()
{
    int load = 0;
    for (auto const& shard : shards_)
        load = std::max(load, shard->getWriteLoad());
    return load;
}

void
ShardedBackend::setDeletePath()
{
    deletePath_ = true;
    for (auto const& shard : shards_)
        shard->setDeletePath();
}

void
ShardedBackend::verify()
{
    for (auto const& shard : shards_)
        shard->verify();
}

int
ShardedBackend::fdRequired() const
{
    int fds = 0;
    for (auto const& shard : shards_)
        fds += shard->fdRequired();
    return fds;
}

std::size_t
ShardedBackend::shardOf(UInt256 const& key, std::size_t shards)
{
    return *(key.end() - 1) % shards;
}

std::string
ShardedBackend::shardPath(std::string const& path, std::size_t index)
{
    return (std::filesystem::path(path) / ("shard-" + std::to_string(index))).string();
}

}  // namespace xrpl::node_store
