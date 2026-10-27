#include <xrpl/nodestore/detail/ManagerImp.h>

#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/detail/DatabaseNodeImp.h>
#include <xrpl/nodestore/detail/ShardedBackend.h>

#include <boost/algorithm/string/predicate.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace xrpl::node_store {

namespace {

constexpr std::size_t kMaxShards = 64;

// Refuses a store at `path` written with another shard count than `shards`.
void
checkShardLayout(std::string const& path, std::size_t shards)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (path.empty() || !fs::is_directory(path, ec))
        return;

    auto const shardExists = [&](std::size_t i) {
        return fs::is_directory(ShardedBackend::shardPath(path, i), ec);
    };
    bool mismatch = false;
    if (shards == 1)
    {
        mismatch = shardExists(0);
    }
    else
    {
        bool hasFiles = false;
        for (auto const& entry : fs::directory_iterator(path, ec))
            hasFiles = hasFiles || entry.is_regular_file(ec);
        mismatch = hasFiles || shardExists(shards) || (shardExists(0) && !shardExists(shards - 1));
    }
    if (mismatch)
    {
        Throw<std::runtime_error>(std::format(
            "node_db path {} holds a store written with another shard count than {}",
            path,
            shards));
    }
}

}  // namespace

ManagerImp&
ManagerImp::instance()
{
    static ManagerImp kInst;
    return kInst;
}

void
ManagerImp::missingBackend()
{
    Throw<std::runtime_error>(
        "Your xrpld.cfg is missing a [node_db] entry, "
        "please see the xrpld-example.cfg file!");
}

// We shouldn't rely on global variables for lifetime management because their
// lifetime is not well-defined. ManagerImp may get destroyed before the Factory
// classes, and then, calling Manager::instance().erase() in the destructors of
// the Factory classes is an undefined behaviour.
void
registerNuDBFactory(Manager& manager);
#if XRPL_ROCKSDB_AVAILABLE
void
registerRocksDBFactory(Manager& manager);
#endif
void
registerNullFactory(Manager& manager);
void
registerMemoryFactory(Manager& manager);

ManagerImp::ManagerImp()
{
    registerNuDBFactory(*this);
#if XRPL_ROCKSDB_AVAILABLE
    registerRocksDBFactory(*this);
#endif
    registerNullFactory(*this);
    registerMemoryFactory(*this);
}

std::unique_ptr<Backend>
ManagerImp::makeBackend(
    Section const& parameters,
    std::size_t burstSize,
    Scheduler& scheduler,
    beast::Journal journal)
{
    std::string const type{get(parameters, Keys::kType)};
    if (type.empty())
        missingBackend();

    auto factory{find(type)};
    if (factory == nullptr)
    {
        missingBackend();
    }

    auto const shards = get<std::size_t>(parameters, Keys::kShards, 1);
    if (shards < 1 || shards > kMaxShards)
    {
        Throw<std::runtime_error>(
            std::format("Invalid shards: {}, must be 1 to {}", shards, kMaxShards));
    }
    auto const path = get(parameters, Keys::kPath);
    checkShardLayout(path, shards);
    if (shards == 1)
    {
        return factory->createInstance(
            NodeObject::kKeyBytes, parameters, burstSize, scheduler, journal);
    }

    std::vector<std::unique_ptr<Backend>> parts;
    parts.reserve(shards);
    for (std::size_t i = 0; i < shards; ++i)
    {
        Section part = parameters;
        part.set(Keys::kPath, ShardedBackend::shardPath(path, i));
        parts.push_back(
            factory->createInstance(NodeObject::kKeyBytes, part, burstSize, scheduler, journal));
    }
    return std::make_unique<ShardedBackend>(path, std::move(parts));
}

std::unique_ptr<Database>
ManagerImp::makeDatabase(
    std::size_t burstSize,
    Scheduler& scheduler,
    int readThreads,
    Section const& config,
    beast::Journal journal)
{
    auto backend{makeBackend(config, burstSize, scheduler, journal)};
    backend->open();
    return std::make_unique<DatabaseNodeImp>(
        scheduler, readThreads, std::move(backend), config, journal);
}

void
ManagerImp::insert(Factory& factory)
{
    std::scoped_lock const _(mutex_);
    list_.push_back(&factory);
}

void
ManagerImp::erase(Factory& factory)
{
    std::scoped_lock const _(mutex_);
    auto const iter =
        std::ranges::find_if(list_, [&factory](Factory* other) { return other == &factory; });
    XRPL_ASSERT(iter != list_.end(), "xrpl::node_store::ManagerImp::erase : valid input");
    list_.erase(iter);
}

Factory*
ManagerImp::find(std::string const& name)
{
    std::scoped_lock const _(mutex_);
    auto const iter = std::ranges::find_if(
        list_, [&name](Factory* other) { return boost::iequals(name, other->getName()); });
    if (iter == list_.end())
        return nullptr;
    return *iter;
}

//------------------------------------------------------------------------------

Manager&
Manager::instance()
{
    return ManagerImp::instance();
}

}  // namespace xrpl::node_store
