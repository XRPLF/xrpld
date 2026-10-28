#include <xrpl/nodestore/Database.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/json/json_forwards.h>
#include <xrpl/json/json_value.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>
#include <xrpl/protocol/SystemParameters.h>
#include <xrpl/protocol/jss.h>

#include <boost/lexical_cast.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::node_store {

namespace {

// About two ledgers of deferred objects at 10k tx/s.
constexpr std::size_t kDefaultMaxDeferredObjects = 600'000;
// The lowest [node_db] max_deferred_objects; the limit is never unbounded.
constexpr std::size_t kMinMaxDeferredObjects = 10'000;

// [node_db] max_deferred_objects raised to the floor; a malformed or negative value throws.
std::size_t
readMaxDeferredObjects(Section const& config)
{
    auto const invalid = [] {
        Throw<std::runtime_error>(
            std::format("Invalid {}, must be a whole number", Keys::kMaxDeferredObjects));
    };
    // Signed, so a negative value is rejected instead of wrapping.
    std::int64_t n = 0;
    try
    {
        n = config.valueOr<std::int64_t>(
            Keys::kMaxDeferredObjects, static_cast<std::int64_t>(kDefaultMaxDeferredObjects));
    }
    catch (boost::bad_lexical_cast const&)
    {
        invalid();
    }
    if (n < 0)
        invalid();
    return std::max(static_cast<std::size_t>(n), kMinMaxDeferredObjects);
}

}  // namespace

Database::Database(
    Scheduler& scheduler,
    int readThreads,
    Section const& config,
    beast::Journal journal)
    : j_(journal)
    , scheduler_(scheduler)
    , earliestLedgerSeq_(get<std::uint32_t>(config, Keys::kEarliestSeq, kXrpLedgerEarliestSeq))
    , requestBundle_(get<int>(config, Keys::kRqBundle, 4))
    , maxDeferredObjects_(readMaxDeferredObjects(config))
    , readThreads_(std::max(1, readThreads))
{
    XRPL_ASSERT(readThreads, "xrpl::node_store::Database::Database : nonzero threads input");

    if (earliestLedgerSeq_ < 1)
        Throw<std::runtime_error>("Invalid earliest_seq");

    if (requestBundle_ < 1 || requestBundle_ > 64)
        Throw<std::runtime_error>("Invalid rq_bundle");

    for (int i = readThreads_.load(); i != 0; --i)
    {
        std::thread t(
            [this](int i) {
                runningThreads_++;

                beast::setCurrentThreadName("db prefetch #" + std::to_string(i));

                decltype(read_) read;

                while (true)
                {
                    {
                        std::unique_lock<std::mutex> lock(readLock_);

                        if (isStopping())
                            break;

                        if (read_.empty())
                        {
                            runningThreads_--;
                            readCondVar_.wait(lock);
                            runningThreads_++;
                        }

                        if (isStopping())
                            break;

                        // extract multiple object at a time to minimize the
                        // overhead of acquiring the mutex.
                        for (int cnt = 0; !read_.empty() && cnt != requestBundle_; ++cnt)
                            read.insert(read_.extract(read_.begin()));
                    }

                    for (auto it = read.begin(); it != read.end(); ++it)
                    {
                        XRPL_ASSERT(
                            !it->second.empty(),
                            "xrpl::node_store::Database::Database : non-empty "
                            "data");

                        auto const& hash = it->first;
                        auto const& data = it->second;
                        auto const seqn = data[0].first;

                        auto const obj = fetchNodeObject(hash, seqn, FetchType::Async);

                        // This could be further optimized: if there are
                        // multiple requests for sequence numbers mapping to
                        // multiple databases by sorting requests such that all
                        // indices mapping to the same database are grouped
                        // together and serviced by a single read.
                        for (auto const& req : data)
                        {
                            req.second(
                                (seqn == req.first) || isSameDB(req.first, seqn)
                                    ? obj
                                    : fetchNodeObject(hash, req.first, FetchType::Async));
                        }
                    }

                    read.clear();
                }

                --runningThreads_;
                --readThreads_;
            },
            i);
        t.detach();
    }
}

Database::~Database()
{
    // NOTE!
    // Any derived class should call the stop() method in its
    // destructor.  Otherwise, occasionally, the derived class may
    // crash during shutdown when its members are accessed by one of
    // these threads after the derived class is destroyed but before
    // this base class is destroyed.
    stop();
}

bool
Database::isStopping() const
{
    return readStopping_.load(std::memory_order_relaxed);
}

void
Database::stop()
{
    stopDeferredWriter();
    {
        std::scoped_lock const lock(readLock_);

        if (!readStopping_.exchange(true, std::memory_order_relaxed))
        {
            JLOG(j_.debug()) << "Clearing read queue because of stop request";
            read_.clear();
            readCondVar_.notify_all();
        }
    }

    JLOG(j_.debug()) << "Waiting for stop request to complete...";

    using namespace std::chrono;

    auto const start = steady_clock::now();

    while (readThreads_.load() != 0)
    {
        XRPL_ASSERT(
            steady_clock::now() - start < 30s,
            "xrpl::node_store::Database::stop : maximum stop duration");
        std::this_thread::yield();
    }

    JLOG(j_.debug())
        << "Stop request completed in "
        << duration_cast<std::chrono::milliseconds>(steady_clock::now() - start).count()
        << " milliseconds";
}

void
Database::asyncFetch(
    UInt256 const& hash,
    std::uint32_t ledgerSeq,
    std::function<void(std::shared_ptr<NodeObject> const&)>&& cb)
{
    std::scoped_lock const lock(readLock_);

    if (!isStopping())
    {
        read_[hash].emplace_back(ledgerSeq, std::move(cb));
        readCondVar_.notify_one();
    }
}

void
Database::importInternal(Backend& dstBackend, Database& srcDB)
{
    Batch batch;
    batch.reserve(kBatchWritePreallocationSize);
    auto storeBatch = [&, fname = __func__] {
        try
        {
            dstBackend.storeBatch(batch);
        }
        catch (std::exception const& e)
        {
            JLOG(j_.error()) << "Exception caught in function " << fname << ". Error: " << e.what();
            return;
        }

        std::uint64_t sz{0};
        for (auto const& nodeObject : batch)
            sz += nodeObject->getData().size();
        storeStats(batch.size(), sz);
        batch.clear();
    };

    srcDB.forEach([&](std::shared_ptr<NodeObject> nodeObject) {
        XRPL_ASSERT(nodeObject, "xrpl::node_store::Database::importInternal : non-null node");
        if (!nodeObject)  // This should never happen
            return;

        batch.emplace_back(std::move(nodeObject));
        if (batch.size() >= kBatchWritePreallocationSize)
            storeBatch();
    });

    if (!batch.empty())
        storeBatch();
}

void
Database::storeDeferred(Batch&& batch, std::uint32_t ledgerSeq, DeferredDone done)
{
    if (batch.empty())
    {
        if (done)
            done(0, std::chrono::microseconds{0});
        return;
    }
    {
        std::scoped_lock const lock(deferredMutex_);
        for (auto const& obj : batch)
            deferred_[obj->getHash()] = obj;
        deferredSize_.store(deferred_.size(), std::memory_order_release);
    }
    pushDeferred({.objects = std::move(batch), .ledgerSeq = ledgerSeq, .done = std::move(done)});
}

void
Database::afterDeferredWrites(std::function<void()> fn)
{
    {
        std::scoped_lock const lock(deferredMutex_);
        if (!deferredQueue_.empty() || deferredWriting_)
        {
            deferredQueue_.push_back(
                {.objects = {},
                 .ledgerSeq = 0,
                 .done = [fn = std::move(fn)](std::size_t, std::chrono::microseconds) { fn(); }});
            deferredCondVar_.notify_all();
            return;
        }
    }
    fn();
}

void
Database::waitDeferredWrites()
{
    std::mutex m;
    std::condition_variable cv;
    bool written = false;
    afterDeferredWrites([&] {
        std::scoped_lock const lock(m);
        written = true;
        cv.notify_all();
    });
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return written; });
}

void
Database::pushDeferred(DeferredBatch&& batch)
{
    {
        std::scoped_lock const lock(deferredMutex_);
        if (!deferredStopping_ && !deferredWriter_.joinable())
        {
            deferredWriterRunning_ = true;
            deferredWriter_ = std::thread([this] { runDeferredWriter(); });
        }
        if (deferredWriterRunning_)
        {
            deferredQueue_.push_back(std::move(batch));
            deferredCondVar_.notify_all();
            return;
        }
    }
    writeBatch(batch);
}

void
Database::writeBatch(DeferredBatch& batch)
{
    auto const start = std::chrono::steady_clock::now();
    if (!batch.objects.empty())
        storeBatch(batch.objects, batch.ledgerSeq);
    auto const elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start);

    // Drop each object from memory only after its backend write; an entry
    // replaced by a later storeDeferred() stays for that batch's write.
    {
        std::scoped_lock const lock(deferredMutex_);
        for (auto const& obj : batch.objects)
        {
            auto const it = deferred_.find(obj->getHash());
            if (it != deferred_.end() && it->second == obj)
                deferred_.erase(it);
        }
        deferredSize_.store(deferred_.size(), std::memory_order_release);
        // Wake waitDeferredBelowLimit() callers now that the count fell.
        deferredCondVar_.notify_all();
    }
    if (batch.done)
        batch.done(batch.objects.size(), elapsed);
}

void
Database::storeBatch(Batch const& batch, std::uint32_t ledgerSeq)
{
    for (auto const& obj : batch)
        store(obj->getType(), Blob(obj->getData()), obj->getHash(), ledgerSeq);
}

void
Database::forEachBackendBatch(Batch const& batch, std::function<void(Batch const&)> const& write)
{
    auto const limit = static_cast<std::size_t>(kBatchWriteLimitSize);
    if (batch.size() <= limit)
    {
        write(batch);
        return;
    }
    for (std::size_t i = 0; i < batch.size(); i += limit)
    {
        auto const end = std::min(i + limit, batch.size());
        write(Batch(
            batch.begin() + static_cast<std::ptrdiff_t>(i),
            batch.begin() + static_cast<std::ptrdiff_t>(end)));
    }
}

void
Database::runDeferredWriter()
{
    beast::setCurrentThreadName("db writer");
    std::unique_lock lock(deferredMutex_);
    while (true)
    {
        deferredCondVar_.wait(
            lock, [this] { return !deferredQueue_.empty() || deferredStopping_; });
        if (deferredQueue_.empty())
        {
            deferredWriterRunning_ = false;
            return;
        }
        auto batch = std::move(deferredQueue_.front());
        deferredQueue_.pop_front();
        deferredWriting_ = true;
        lock.unlock();
        // An exception still ends the process; log which ledger's batch failed first.
        try
        {
            writeBatch(batch);
        }
        catch (std::exception const& e)
        {
            JLOG(j_.fatal()) << "NodeStore deferred write of ledger " << batch.ledgerSeq
                             << " failed: " << e.what();
            throw;
        }
        catch (...)
        {
            JLOG(j_.fatal()) << "NodeStore deferred write of ledger " << batch.ledgerSeq
                             << " failed: unknown exception";
            throw;
        }
        lock.lock();
        deferredWriting_ = false;
    }
}

void
Database::stopDeferredWriter()
{
    {
        std::scoped_lock const lock(deferredMutex_);
        deferredStopping_ = true;
        deferredCondVar_.notify_all();
    }
    // The writer drains the queue before it returns.
    if (deferredWriter_.joinable())
        deferredWriter_.join();
}

std::size_t
Database::deferredCount() const
{
    return deferredSize_.load(std::memory_order_acquire);
}

std::chrono::microseconds
Database::waitDeferredBelowLimit()
{
    auto const belowLimit = [this] {
        return deferred_.size() <= maxDeferredObjects_ || deferredStopping_;
    };
    std::unique_lock lock(deferredMutex_);
    if (belowLimit())
        return std::chrono::microseconds{0};
    deferredWaits_.fetch_add(1, std::memory_order_relaxed);
    auto const start = std::chrono::steady_clock::now();
    deferredCondVar_.wait(lock, belowLimit);
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start);
}

std::uint64_t
Database::deferredWaits() const
{
    return deferredWaits_.load(std::memory_order_relaxed);
}

std::size_t
Database::maxDeferredObjects() const
{
    return maxDeferredObjects_;
}

std::shared_ptr<NodeObject>
Database::fetchDeferred(UInt256 const& hash) const
{
    if (deferredSize_.load(std::memory_order_acquire) == 0)
        return nullptr;
    std::scoped_lock const lock(deferredMutex_);
    auto const it = deferred_.find(hash);
    return it == deferred_.end() ? nullptr : it->second;
}

// Perform a fetch and report the time it took
std::shared_ptr<NodeObject>
Database::fetchNodeObject(
    UInt256 const& hash,
    std::uint32_t ledgerSeq,
    FetchType fetchType,
    bool duplicate)
{
    FetchReport fetchReport(fetchType);

    using namespace std::chrono;
    auto const begin{steady_clock::now()};

    auto nodeObject = fetchDeferred(hash);
    if (nodeObject)
    {
        fetchReport.wasFound = true;
    }
    else
    {
        nodeObject = fetchNodeObject(hash, ledgerSeq, fetchReport, duplicate);
    }
    auto const dur = steady_clock::now() - begin;
    fetchDurationUs_ += duration_cast<microseconds>(dur).count();
    if (nodeObject)
    {
        ++fetchHitCount_;
        fetchSz_ += nodeObject->getData().size();
    }
    ++fetchTotalCount_;

    fetchReport.elapsed = duration_cast<milliseconds>(dur);
    scheduler_.onFetch(fetchReport);
    return nodeObject;
}

void
Database::getCountsJson(json::Value& obj)
{
    XRPL_ASSERT(obj.isObject(), "xrpl::node_store::Database::getCountsJson : valid input type");

    {
        std::unique_lock<std::mutex> const lock(readLock_);
        obj["read_queue"] = static_cast<json::UInt>(read_.size());
    }

    obj["read_threads_total"] = readThreads_.load();
    obj["read_threads_running"] = runningThreads_.load();
    obj["read_request_bundle"] = requestBundle_;

    obj[jss::node_writes] = std::to_string(storeCount_);
    obj[jss::node_reads_total] = std::to_string(fetchTotalCount_);
    obj[jss::node_reads_hit] = std::to_string(fetchHitCount_);
    obj[jss::node_written_bytes] = std::to_string(storeSz_);
    obj[jss::node_read_bytes] = std::to_string(fetchSz_);
    obj[jss::node_reads_duration_us] = std::to_string(fetchDurationUs_);
}

}  // namespace xrpl::node_store
