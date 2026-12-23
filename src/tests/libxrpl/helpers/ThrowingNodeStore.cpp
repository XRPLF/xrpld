#include <tests/libxrpl/helpers/ThrowingNodeStore.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace xrpl::test {

namespace {

/**
 * @brief A type that a read throws and that does not derive from std::exception.
 */
struct NotAnException
{
};

}  // namespace

class ThrowingBackendFactory::Backend final : public node_store::Backend
{
    ThrowingBackendFactory& factory_;
    std::unique_ptr<node_store::Backend> inner_;

public:
    /**
     * @brief Construct the backend.
     *
     * @param factory The factory that holds the throw state.
     * @param inner The backend that holds the nodes.
     */
    Backend(ThrowingBackendFactory& factory, std::unique_ptr<node_store::Backend> inner)
        : factory_(factory), inner_(std::move(inner))
    {
    }

    /**
     * @brief Get the name of the inner backend.
     *
     * @return The name.
     */
    std::string
    getName() override
    {
        return inner_->getName();
    }

    /**
     * @brief Open the inner backend.
     *
     * @param createIfMissing Whether to create the database if it does not exist.
     */
    void
    open(bool createIfMissing) override
    {
        inner_->open(createIfMissing);
    }

    /**
     * @brief Get whether the inner backend is open.
     *
     * @return Whether it is open.
     */
    bool
    isOpen() override
    {
        return inner_->isOpen();
    }

    /**
     * @brief Close the inner backend.
     */
    void
    close() override
    {
        inner_->close();
    }

    /**
     * @brief Fetch one object from the inner backend, or fail.
     *
     * The read fails in the way that the factory is armed for, or throws when its key is marked
     * as bad. A read that the factory holds at a gate waits for the release first, and then
     * throws if the gate says so.
     *
     * @param hash The hash of the object.
     * @param pObject Where to put the object.
     * @return The result of the inner backend, or the status that the factory is armed with.
     */
    node_store::Status
    fetch(UInt256 const& hash, std::shared_ptr<NodeObject>* pObject) override
    {
        auto outcome = factory_.getOutcome(hash);
        if (auto* const gate = factory_.gate_.exchange(nullptr);
            gate != nullptr && gate->hold() == Gate::AfterRelease::Throw)
        {
            outcome = Failure::StdException;
        }
        // A read that returns a status does not throw, so it is not counted.
        if (auto const* const status = std::get_if<node_store::Status>(&outcome))
            return *status;
        auto const failure = std::get<Failure>(outcome);
        if (failure == Failure::None)
            return inner_->fetch(hash, pObject);

        ++factory_.throwCount_;
        if (failure == Failure::Other)
        {
            // The type is not a std::exception on purpose, to reach a catch-all handler.
            // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
            throw NotAnException{};
        }
        Throw<std::runtime_error>(kReadError);
    }

    /**
     * @brief Store a copy of one object in the inner backend.
     *
     * @param object The object to store.
     */
    void
    store(std::shared_ptr<NodeObject> const& object) override
    {
        // The memory backend keeps the pointer it is given. A copy is stored, so that the
        // cache of the node database is the only owner of its object and a sweep can drop it.
        inner_->store(
            NodeObject::createObject(
                object->getType(), Blob(object->getData()), object->getHash()));
    }

    /**
     * @brief Store a copy of each object of a batch in the inner backend.
     *
     * @param batch The objects to store.
     */
    void
    storeBatch(node_store::Batch const& batch) override
    {
        for (auto const& object : batch)
            store(object);
    }

    /**
     * @brief Synchronize the inner backend.
     */
    void
    sync() override
    {
        inner_->sync();
    }

    /**
     * @brief Visit every object of the inner backend.
     *
     * @param visitor The function to call with each object.
     */
    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)> visitor) override
    {
        inner_->forEach(std::move(visitor));
    }

    /**
     * @brief Get the number of pending writes of the inner backend.
     *
     * @return The number of writes.
     */
    int
    getWriteLoad() override
    {
        return inner_->getWriteLoad();
    }

    /**
     * @brief Make the inner backend remove its contents when it is destroyed.
     */
    void
    setDeletePath() override
    {
        inner_->setDeletePath();
    }

    /**
     * @brief Get the number of file descriptors that the inner backend needs.
     *
     * @return The number of file descriptors.
     */
    [[nodiscard]] int
    fdRequired() const override
    {
        return inner_->fdRequired();
    }
};

ThrowingBackendFactory::Gate::AfterRelease
ThrowingBackendFactory::Gate::hold()
{
    *entered_.lock() = true;
    arrived_.notify_all();
    released_.wait();
    return afterRelease_;
}

bool
ThrowingBackendFactory::Gate::waitForRead()
{
    auto entered = entered_.lock<std::unique_lock>();
    return arrived_.wait_for(entered, kHangGuard, [&entered] { return *entered; });
}

ThrowingBackendFactory::ThrowingBackendFactory()
{
    node_store::Manager::instance().insert(*this);
}

ThrowingBackendFactory::~ThrowingBackendFactory()
{
    node_store::Manager::instance().erase(*this);
}

std::unique_ptr<node_store::Backend>
ThrowingBackendFactory::createInstance(
    std::size_t keyBytes,
    Section const& parameters,
    std::size_t burstSize,
    node_store::Scheduler& scheduler,
    beast::Journal journal)
{
    auto* const memory = node_store::Manager::instance().find("memory");
    if (memory == nullptr)
        Throw<std::logic_error>("ThrowingBackendFactory: no memory backend");
    return std::make_unique<Backend>(
        *this, memory->createInstance(keyBytes, parameters, burstSize, scheduler, journal));
}

void
ThrowingBackendFactory::armStatus(node_store::Status status)
{
    if (status == node_store::Status::Ok)
        Throw<std::logic_error>("ThrowingBackendFactory: Status::Ok is not a read error");
    outcome_ = status;
}

void
ThrowingBackendFactory::markBad(UInt256 const& key)
{
    // The node of the key is allocated before the lock.
    std::set<UInt256> bad{key};
    bad_.lock()->merge(bad);
}

void
ThrowingBackendFactory::holdNextRead(Gate& gate, Gate::AfterRelease afterRelease)
{
    // The store of the pointer is what lets the backend see the gate, so it comes last.
    gate.afterRelease_ = afterRelease;
    gate_ = &gate;
}

ThrowingBackendFactory::Outcome
ThrowingBackendFactory::getOutcome(UInt256 const& key) const
{
    if (auto const outcome = outcome_.load(); outcome != Outcome{Failure::None})
        return outcome;
    return bad_.lock()->contains(key) ? Failure::StdException : Failure::None;
}

}  // namespace xrpl::test
