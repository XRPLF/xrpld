#pragma once

#include <xrpl/beast/type_name.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * Manages all counted object types.
 */
class CountedObjects
{
public:
    static CountedObjects&
    getInstance() noexcept;

    using Entry = std::pair<std::string, int>;
    using List = std::vector<Entry>;

    [[nodiscard]] List
    getCounts(int minimumThreshold) const;

public:
    /**
     * Implementation for @ref CountedObject.
     *
     * The count is kept in kShards cache-line-sized shards, one picked per
     * thread, so threads making and destroying objects at once do not contend
     * on one cache line; a shard alone can go negative, their sum cannot.
     *
     * @internal
     */
    class Counter
    {
    public:
        static constexpr std::size_t kShards = 16;

        Counter(std::string name) noexcept : name_(std::move(name))
        {
            // Insert ourselves at the front of the lock-free linked list
            CountedObjects& instance = CountedObjects::getInstance();
            Counter* head = nullptr;

            do
            {
                head = instance.head_.load();
                next_ = head;
            } while (instance.head_.exchange(this) != head);

            ++instance.count_;
        }

        ~Counter() noexcept = default;

        void
        increment() noexcept
        {
            shards_[shardIndex()].count.fetch_add(1, std::memory_order_relaxed);
        }

        void
        decrement() noexcept
        {
            shards_[shardIndex()].count.fetch_sub(1, std::memory_order_relaxed);
        }

        [[nodiscard]] int
        getCount() const noexcept
        {
            int count = 0;
            for (auto const& shard : shards_)
                count += shard.count.load(std::memory_order_relaxed);
            return count;
        }

        [[nodiscard]] Counter*
        getNext() const noexcept
        {
            return next_;
        }

        [[nodiscard]] std::string const&
        getName() const noexcept
        {
            return name_;
        }

    private:
        // 128 bytes: the largest cache line among the targets.
        struct alignas(128) Shard
        {
            std::atomic<int> count{0};
        };

        // The calling thread's shard, fixed for the thread's life.
        static std::size_t
        shardIndex() noexcept
        {
            static std::atomic<std::size_t> nextThread{0};
            thread_local std::size_t const kIndex =
                nextThread.fetch_add(1, std::memory_order_relaxed) % kShards;
            return kIndex;
        }

        std::string const name_;
        std::array<Shard, kShards> shards_{};
        Counter* next_;
    };

private:
    CountedObjects() noexcept;
    ~CountedObjects() noexcept = default;

private:
    std::atomic<int> count_;
    std::atomic<Counter*> head_;
};

//------------------------------------------------------------------------------

/**
 * Tracks the number of instances of an object.
 *
 * Derived classes have their instances counted automatically. This is used
 * for reporting purposes.
 *
 * @ingroup basics
 */
template <class Object>
class CountedObject
{
private:
    static auto&
    getCounter() noexcept
    {
        static CountedObjects::Counter kC{beast::typeName<Object>()};
        return kC;
    }

    CountedObject() noexcept
    {
        getCounter().increment();
    }

    CountedObject(CountedObject const&) noexcept
    {
        getCounter().increment();
    }

    CountedObject&
    operator=(CountedObject const&) noexcept = default;

public:
    ~CountedObject() noexcept
    {
        getCounter().decrement();
    }

    friend Object;
};

}  // namespace xrpl
