#include <xrpl/nodestore/detail/DatabaseRotatingImp.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DatabaseRotating.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/nodestore/detail/KeyFilter.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace xrpl::node_store {

namespace {

// [node_db] rotation_filter: absent or 0 is off, 1 is on, anything else refuses to start.
bool
readRotationFilter(Section const& config)
{
    auto const value = config.get(Keys::kRotationFilter);
    if (!value || *value == "0")
        return false;
    if (*value == "1")
        return true;
    Throw<std::runtime_error>(std::format(
        "Invalid {}, {} must be 0 or 1", Sections::kNodeDatabase, Keys::kRotationFilter));
}

}  // namespace

DatabaseRotatingImp::DatabaseRotatingImp(
    Scheduler& scheduler,
    int readThreads,
    std::shared_ptr<Backend> writableBackend,
    std::shared_ptr<Backend> archiveBackend,
    Section const& config,
    beast::Journal j)
    : DatabaseRotating(scheduler, readThreads, config, j)
    , writableBackend_(std::move(writableBackend))
    , archiveBackend_(std::move(archiveBackend))
    , rotationFilter_(readRotationFilter(config))
{
    JLOG(j_.info()) << Keys::kRotationFilter << " " << (rotationFilter_ ? 1 : 0);
    if (writableBackend_)
        fdRequired_ += writableBackend_->fdRequired();
    if (archiveBackend_)
        fdRequired_ += archiveBackend_->fdRequired();
}

void
DatabaseRotatingImp::rotate(
    std::unique_ptr<node_store::Backend>&& newBackend,
    std::function<void(std::string const& writableName, std::string const& archiveName)> const& f)
{
    // Pass these two names to the callback function
    std::string const newWritableBackendName = newBackend->getName();
    std::string newArchiveBackendName;
    // Hold on to current archive backend pointer until after the
    // callback finishes. Only then will the archive directory be
    // deleted.
    std::shared_ptr<node_store::Backend> oldArchiveBackend;
    std::uint64_t copyForwards = 0;
    // Allocated and released outside the lock; 16 MiB each.
    auto newFilter = rotationFilter_ ? std::make_shared<KeyFilter>() : nullptr;
    std::shared_ptr<KeyFilter> oldArchiveFilter;
    {
        std::scoped_lock const lock(mutex_);

        archiveBackend_->setDeletePath();
        oldArchiveBackend = std::move(archiveBackend_);
        oldArchiveFilter = std::move(archiveFilter_);

        archiveBackend_ = std::move(writableBackend_);
        archiveFilter_ = std::move(writableFilter_);
        newArchiveBackendName = archiveBackend_->getName();

        writableBackend_ = std::move(newBackend);
        writableFilter_ = std::move(newFilter);

        copyForwards = copyForwardCount_.exchange(0, std::memory_order_relaxed);
    }

    if (copyForwards > 0)
    {
        JLOG(j_.warn()) << "Rotating: copied forward " << copyForwards
                        << " archive-served reads into the writable backend "
                           "during the rotation window";
    }

    f(newWritableBackendName, newArchiveBackendName);
}

void
DatabaseRotatingImp::setRotationInFlight(bool inFlight)
{
    rotationInFlight_.store(inFlight, std::memory_order_release);
    JLOG(j_.debug()) << "Rotating: copy-forward on archive reads "
                     << (inFlight ? "enabled" : "disabled");
}

std::shared_ptr<KeyFilter const>
DatabaseRotatingImp::archiveFilter() const
{
    std::scoped_lock const lock(mutex_);
    return archiveFilter_;
}

std::uint64_t
DatabaseRotatingImp::copiedForward() const
{
    return copiedForward_.load(std::memory_order_relaxed);
}

std::pair<std::shared_ptr<Backend>, std::shared_ptr<KeyFilter>>
DatabaseRotatingImp::writableWithFilter() const
{
    std::scoped_lock const lock(mutex_);
    return {writableBackend_, writableFilter_};
}

std::string
DatabaseRotatingImp::getName() const
{
    std::scoped_lock const lock(mutex_);
    return writableBackend_->getName();
}

std::int32_t
DatabaseRotatingImp::getWriteLoad() const
{
    std::scoped_lock const lock(mutex_);
    return writableBackend_->getWriteLoad();
}

void
DatabaseRotatingImp::importDatabase(Database& source)
{
    // The import writes past the filter, so the backend's keys are no longer all recorded.
    auto const backend = [&] {
        std::scoped_lock const lock(mutex_);
        writableFilter_.reset();
        return writableBackend_;
    }();

    importInternal(*backend, source);
}

void
DatabaseRotatingImp::sync()
{
    std::scoped_lock const lock(mutex_);
    writableBackend_->sync();
}

void
DatabaseRotatingImp::store(NodeObjectType type, Blob&& data, UInt256 const& hash, std::uint32_t)
{
    auto const nObj = NodeObject::createObject(type, std::move(data), hash);

    auto const [backend, filter] = writableWithFilter();
    if (filter)
        filter->insert(hash);
    backend->store(nObj);
    storeStats(1, nObj->getData().size());
}

void
DatabaseRotatingImp::storeBatch(Batch const& batch, std::uint32_t)
{
    // Each part goes to the backend that is writable when the part starts.
    forEachBackendBatch(batch, [this](Batch const& part) {
        auto const [backend, filter] = writableWithFilter();
        if (filter)
        {
            for (auto const& obj : part)
                filter->insert(obj->getHash());
        }
        backend->storeBatch(part);
    });
    std::uint64_t bytes = 0;
    for (auto const& obj : batch)
        bytes += obj->getData().size();
    storeStats(batch.size(), bytes);
}

void
DatabaseRotatingImp::sweep()
{
    // Nothing to do.
}

std::shared_ptr<NodeObject>
DatabaseRotatingImp::fetchNodeObject(
    UInt256 const& hash,
    std::uint32_t,
    FetchReport& fetchReport,
    bool duplicate)
{
    auto const fetch = [&](std::shared_ptr<Backend> const& backend) {
        Status status = Status::Ok;
        std::shared_ptr<NodeObject> nodeObject;
        try
        {
            status = backend->fetch(hash, &nodeObject);
        }
        catch (std::exception const& e)
        {
            JLOG(j_.fatal()) << "Exception, " << e.what();
            rethrow();
        }

        switch (status)
        {
            case Status::Ok:
            case Status::NotFound:
                break;
            case Status::DataCorrupt:
                JLOG(j_.fatal()) << "Corrupt NodeObject #" << hash;
                break;
            default:
                JLOG(j_.warn()) << "Unknown status=" << static_cast<int>(status);
                break;
        }

        return nodeObject;
    };

    // See if the node object exists in the cache
    std::shared_ptr<NodeObject> nodeObject;

    auto [writable, archive] = [&] {
        std::scoped_lock const lock(mutex_);
        return std::make_pair(writableBackend_, archiveBackend_);
    }();

    // Try to fetch from the writable backend
    nodeObject = fetch(writable);
    if (!nodeObject)
    {
        // Otherwise try to fetch from the archive backend
        nodeObject = fetch(archive);
        if (nodeObject)
        {
            // Refresh the writable backend pointer, with its filter
            std::shared_ptr<KeyFilter> filter;
            std::tie(writable, filter) = writableWithFilter();

            // Update writable backend with data from the archive backend.
            // While a rotation is in flight, ordinary (duplicate == false)
            // reads served by the archive are copied forward too: the
            // archive is about to be deleted, and a body canonicalized
            // into the cache after the freshen getKeys() snapshot would
            // otherwise survive only in RAM once the archive is dropped.
            if (duplicate || rotationInFlight_.load(std::memory_order_acquire))
            {
                if (!duplicate)
                    copyForwardCount_.fetch_add(1, std::memory_order_relaxed);
                copiedForward_.fetch_add(1, std::memory_order_relaxed);
                if (filter)
                    filter->insert(hash);
                writable->store(nodeObject);
            }
        }
    }

    if (nodeObject)
        fetchReport.wasFound = true;

    return nodeObject;
}

void
DatabaseRotatingImp::forEach(std::function<void(std::shared_ptr<NodeObject>)> f)
{
    auto [writable, archive] = [&] {
        std::scoped_lock const lock(mutex_);
        return std::make_pair(writableBackend_, archiveBackend_);
    }();

    // Iterate the writable backend
    writable->forEach(f);

    // Iterate the archive backend
    archive->forEach(f);
}

}  // namespace xrpl::node_store
