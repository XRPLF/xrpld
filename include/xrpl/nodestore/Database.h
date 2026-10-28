#pragma once

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/TaggedCache.ipp>  // IWYU pragma: keep
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/json/json_value.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl {
class Section;
}  // namespace xrpl

namespace xrpl::node_store {

/**
 * Persistency layer for NodeObject
 *
 * A Node is a ledger object which is uniquely identified by a key, which is
 * the 256-bit hash of the body of the node. The payload is a variable length
 * block of serialized data.
 *
 * All ledger data is stored as node objects and as such, needs to be persisted
 * between launches. Furthermore, since the set of node objects will in
 * general be larger than the amount of available memory, purged node objects
 * which are later accessed must be retrieved from the node store.
 *
 * @see NodeObject
 */
class Database
{
public:
    Database() = delete;

    /**
     * Construct the node store.
     *
     * @param scheduler The scheduler to use for performing asynchronous tasks.
     * @param readThreads The number of asynchronous read threads to create.
     * @param config The configuration settings
     * @param journal Destination for logging output.
     */
    Database(Scheduler& scheduler, int readThreads, Section const& config, beast::Journal j);

    /**
     * Destroy the node store.
     * All pending operations are completed, pending writes flushed,
     * and files closed before this returns.
     */
    virtual ~Database();

    /**
     * Retrieve the name associated with this backend.
     * This is used for diagnostics and may not reflect the actual path
     * or paths used by the underlying backend.
     */
    virtual std::string
    getName() const = 0;

    /**
     * Import objects from another database.
     */
    virtual void
    importDatabase(Database& source) = 0;

    /**
     * Retrieve the estimated number of pending write operations.
     * This is used for diagnostics.
     */
    virtual std::int32_t
    getWriteLoad() const = 0;

    /**
     * Store the object.
     *
     * The caller's Blob parameter is overwritten.
     *
     * @param type The type of object.
     * @param data The payload of the object. The caller's
     *             variable is overwritten.
     * @param hash The 256-bit hash of the payload data.
     * @param ledgerSeq The sequence of the ledger the object belongs to.
     *
     * @return `true` if the object was stored?
     */
    virtual void
    store(NodeObjectType type, Blob&& data, UInt256 const& hash, std::uint32_t ledgerSeq) = 0;

    /**
     * Called once a deferred batch is in the backend, with its object count
     * and the time its write took.
     */
    using DeferredDone =
        std::function<void(std::size_t objects, std::chrono::microseconds elapsed)>;

    /**
     * Make objects fetchable at once and hand their backend writes to the
     * deferred writer thread, which writes batches in the order deferred.
     *
     * Until written, fetchNodeObject() and asyncFetch() return the objects
     * from memory, ahead of any cache or backend lookup.
     *
     * @note This can be called concurrently.
     * @param batch The objects to store.
     * @param ledgerSeq The sequence of the ledger the objects belong to.
     * @param done Called on the writer thread once the batch is written.
     */
    void
    storeDeferred(Batch&& batch, std::uint32_t ledgerSeq, DeferredDone done = {});

    /**
     * Run a function once every batch deferred before the call is in the
     * backend.
     *
     * @param fn Run at once on the caller when no deferred batch is pending,
     *        otherwise on the writer thread after those batches; it must not
     *        call waitDeferredWrites().
     */
    void
    afterDeferredWrites(std::function<void()> fn);

    /**
     * Block until every batch deferred before the call is in the backend.
     */
    void
    waitDeferredWrites();

    /**
     * Distinct objects deferred and not yet written.
     */
    [[nodiscard]] std::size_t
    deferredCount() const;

    /**
     * Block until deferredCount() is at or below maxDeferredObjects(), or the
     * writer is stopping.
     *
     * @return The time spent waiting, zero when no wait was needed.
     */
    std::chrono::microseconds
    waitDeferredBelowLimit();

    /**
     * Calls to waitDeferredBelowLimit() that had to wait.
     */
    [[nodiscard]] std::uint64_t
    deferredWaits() const;

    /**
     * The [node_db] max_deferred_objects limit on deferredCount().
     */
    [[nodiscard]] std::size_t
    maxDeferredObjects() const;

    /**
     * Check if two ledgers are in the same database
     *
     * If these two sequence numbers map to the same database,
     * the result of a fetch with either sequence number would
     * be identical.
     *
     * @param s1 The first sequence number
     * @param s2 The second sequence number
     *
     * @return 'true' if both ledgers would be in the same DB
     */
    virtual bool
    isSameDB(std::uint32_t s1, std::uint32_t s2) = 0;

    virtual void
    sync() = 0;

    /**
     * Fetch a node object.
     * If the object is known to be not in the database, isn't found in the
     * database during the fetch, or failed to load correctly during the fetch,
     * `nullptr` is returned.
     *
     * @note This can be called concurrently.
     * @param hash The key of the object to retrieve.
     * @param ledgerSeq The sequence of the ledger where the object is stored.
     * @param fetchType the type of fetch, synchronous or asynchronous.
     * @return The object, or nullptr if it couldn't be retrieved.
     */
    std::shared_ptr<NodeObject>
    fetchNodeObject(
        UInt256 const& hash,
        std::uint32_t ledgerSeq = 0,
        FetchType fetchType = FetchType::Synchronous,
        bool duplicate = false);

    /**
     * Fetch an object without waiting.
     * If I/O is required to determine whether or not the object is present,
     * `false` is returned. Otherwise, `true` is returned and `object` is set
     * to refer to the object, or `nullptr` if the object is not present.
     * If I/O is required, the I/O is scheduled and `true` is returned
     *
     * @note This can be called concurrently.
     * @param hash The key of the object to retrieve
     * @param ledgerSeq The sequence of the ledger where the
     *         object is stored.
     * @param callback Callback function when read completes
     */
    virtual void
    asyncFetch(
        UInt256 const& hash,
        std::uint32_t ledgerSeq,
        std::function<void(std::shared_ptr<NodeObject> const&)>&& callback);

    /**
     * Remove expired entries from the positive and negative caches.
     */
    virtual void
    sweep() = 0;

    /**
     * Gather statistics pertaining to read and write activities.
     *
     * @param obj Json object reference into which to place counters.
     */
    std::uint64_t
    getStoreCount() const
    {
        return storeCount_;
    }

    std::uint32_t
    getFetchTotalCount() const
    {
        return fetchTotalCount_;
    }

    std::uint32_t
    getFetchHitCount() const
    {
        return fetchHitCount_;
    }

    std::uint64_t
    getStoreSize() const
    {
        return storeSz_;
    }

    std::uint32_t
    getFetchSize() const
    {
        return fetchSz_;
    }

    void
    getCountsJson(json::Value& obj);

    /**
     * Returns the number of file descriptors the database expects to need
     */
    int
    fdRequired() const
    {
        return fdRequired_;
    }

    virtual void
    stop();

    bool
    isStopping() const;

    /**
     * @return The earliest ledger sequence allowed
     */
    [[nodiscard]] std::uint32_t
    earliestLedgerSeq() const noexcept
    {
        return earliestLedgerSeq_;
    }

protected:
    beast::Journal const j_;
    Scheduler& scheduler_;
    int fdRequired_{0};

    std::atomic<std::uint32_t> fetchHitCount_{0};
    std::atomic<std::uint32_t> fetchSz_{0};

    // The default is XRP_LEDGER_EARLIEST_SEQ (32570) to match the XRP ledger
    // network's earliest allowed ledger sequence. Can be set through the
    // configuration file using the 'earliest_seq' field under the 'node_db'
    // stanza. If specified, the value must be greater than zero.
    // Only unit tests or alternate
    // networks should change this value.
    std::uint32_t const earliestLedgerSeq_;

    // The maximum number of requests a thread extracts from the queue in an
    // attempt to minimize the overhead of mutex acquisition. This is an
    // advanced tunable, via the config file. The default value is 4.
    int const requestBundle_;

    void
    storeStats(std::uint64_t count, std::uint64_t sz)
    {
        XRPL_ASSERT(count <= sz, "xrpl::node_store::Database::storeStats : valid inputs");
        storeCount_ += count;
        storeSz_ += sz;
    }

    // Called by the public import function
    void
    importInternal(Backend& dstBackend, Database& srcDB);

    void
    updateFetchMetrics(uint64_t fetches, uint64_t hits, uint64_t duration)
    {
        fetchTotalCount_ += fetches;
        fetchHitCount_ += hits;
        fetchDurationUs_ += duration;
    }

    /**
     * Write objects to the backend, as store() does for each; the deferred
     * writer's path.
     *
     * @param batch The objects to write.
     * @param ledgerSeq The sequence of the ledger the objects belong to.
     */
    virtual void
    storeBatch(Batch const& batch, std::uint32_t ledgerSeq);

    /**
     * Call `write` on `batch` in parts of at most kBatchWriteLimitSize
     * objects, the most a Backend::storeBatch() takes.
     */
    static void
    forEachBackendBatch(Batch const& batch, std::function<void(Batch const&)> const& write);

    /**
     * The deferred object with this hash, or nullptr if none is pending.
     */
    [[nodiscard]] std::shared_ptr<NodeObject>
    fetchDeferred(UInt256 const& hash) const;

private:
    std::atomic<std::uint64_t> storeCount_{0};
    std::atomic<std::uint64_t> storeSz_{0};
    std::atomic<std::uint64_t> fetchTotalCount_{0};
    std::atomic<std::uint64_t> fetchDurationUs_{0};
    std::atomic<std::uint64_t> storeDurationUs_{0};

    mutable std::mutex readLock_;
    std::condition_variable readCondVar_;

    // reads to do
    std::map<
        UInt256,
        std::vector<
            std::pair<std::uint32_t, std::function<void(std::shared_ptr<NodeObject> const&)>>>>
        read_;

    struct DeferredBatch
    {
        Batch objects;
        std::uint32_t ledgerSeq;
        DeferredDone done;
    };

    // Objects from storeDeferred() not yet in the backend, by hash, and the
    // batches the writer thread still has to write, oldest first.
    mutable std::mutex deferredMutex_;
    std::condition_variable deferredCondVar_;
    // The [node_db] max_deferred_objects limit and the waits it has caused.
    std::size_t const maxDeferredObjects_;
    std::atomic<std::uint64_t> deferredWaits_{0};
    HashMap<UInt256, std::shared_ptr<NodeObject>> deferred_;
    std::deque<DeferredBatch> deferredQueue_;
    std::atomic<std::size_t> deferredSize_{0};
    bool deferredWriting_ = false;
    bool deferredWriterRunning_ = false;
    bool deferredStopping_ = false;
    std::thread deferredWriter_;

    // Queue a batch for the writer thread, starting it on first use; once the
    // writer has stopped, write the batch on the caller instead.
    void
    pushDeferred(DeferredBatch&& batch);

    // Write one batch to the backend and drop its objects from memory.
    void
    writeBatch(DeferredBatch& batch);

    // The writer thread: write queued batches in order until stopped and
    // drained.
    void
    runDeferredWriter();

    // Drain and join the writer thread.
    void
    stopDeferredWriter();

    std::atomic<bool> readStopping_ = false;
    std::atomic<int> readThreads_ = 0;
    std::atomic<int> runningThreads_ = 0;

    virtual std::shared_ptr<NodeObject>
    fetchNodeObject(
        UInt256 const& hash,
        std::uint32_t ledgerSeq,
        FetchReport& fetchReport,
        bool duplicate) = 0;

    /**
     * Visit every object in the database
     * This is usually called during import.
     *
     * @note This routine will not be called concurrently with itself
     *       or other methods.
     * @see import
     */
    virtual void
    forEach(std::function<void(std::shared_ptr<NodeObject>)> f) = 0;

    void
    threadEntry();
};

}  // namespace xrpl::node_store
