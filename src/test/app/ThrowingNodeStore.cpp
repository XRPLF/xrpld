#include <test/app/ThrowingNodeStore.h>

#include <test/jtx/envconfig.h>

#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace xrpl::test {

namespace {

/**
 * @brief A type that a read throws and that does not derive from std::exception.
 */
struct NotAnException
{
};

}  // namespace

class ThrowingNodeStore::Backend final : public node_store::Backend
{
public:
    /**
     * @brief Construct the backend.
     *
     * @param factory The factory that holds the armed state.
     * @param inner The backend that holds the nodes.
     */
    Backend(ThrowingNodeStore& factory, std::unique_ptr<node_store::Backend> inner)
        : factory_(factory), inner_(std::move(inner))
    {
    }

    std::string
    getName() override
    {
        return inner_->getName();
    }

    void
    open(bool createIfMissing) override
    {
        inner_->open(createIfMissing);
    }

    bool
    isOpen() override
    {
        return inner_->isOpen();
    }

    void
    close() override
    {
        inner_->close();
    }

    node_store::Status
    fetch(UInt256 const& hash, std::shared_ptr<NodeObject>* pObject) override
    {
        auto failure = factory_.failure_.load();
        if (auto* const gate = factory_.gate_.exchange(nullptr))
        {
            gate->hold();
            failure = Failure::StdException;
        }
        if (failure == Failure::None)
            return inner_->fetch(hash, pObject);

        ++factory_.thrown_;
        if (failure == Failure::Other)
        {
            // The type is not a std::exception on purpose, to reach a catch-all handler.
            // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
            throw NotAnException{};
        }
        Throw<std::runtime_error>(kReadError);
    }

    void
    store(std::shared_ptr<NodeObject> const& object) override
    {
        // The memory backend keeps the pointer it is given. A copy is stored, so that the
        // cache of the node database is the only owner of its object and a sweep can drop it.
        inner_->store(
            NodeObject::createObject(
                object->getType(), Blob{object->getData()}, object->getHash()));
    }

    void
    storeBatch(node_store::Batch const& batch) override
    {
        for (auto const& object : batch)
            store(object);
    }

    void
    sync() override
    {
        inner_->sync();
    }

    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)> f) override
    {
        inner_->forEach(std::move(f));
    }

    int
    getWriteLoad() override
    {
        return inner_->getWriteLoad();
    }

    void
    setDeletePath() override
    {
        inner_->setDeletePath();
    }

    [[nodiscard]] int
    fdRequired() const override
    {
        return inner_->fdRequired();
    }

private:
    ThrowingNodeStore& factory_;
    std::unique_ptr<node_store::Backend> inner_;
};

void
ThrowingNodeStore::Gate::hold()
{
    {
        std::scoped_lock const lock(mutex_);
        entered_ = true;
    }
    arrived_.notify_all();
    released_.wait();
}

bool
ThrowingNodeStore::Gate::waitForRead()
{
    std::unique_lock lock(mutex_);
    return arrived_.wait_for(lock, kHangGuard, [this] { return entered_; });
}

ThrowingNodeStore::ThrowingNodeStore()
{
    node_store::Manager::instance().insert(*this);
}

ThrowingNodeStore::~ThrowingNodeStore()
{
    node_store::Manager::instance().erase(*this);
}

std::unique_ptr<node_store::Backend>
ThrowingNodeStore::createInstance(
    std::size_t keyBytes,
    Section const& parameters,
    std::size_t burstSize,
    node_store::Scheduler& scheduler,
    beast::Journal journal)
{
    auto* const memory = node_store::Manager::instance().find("memory");
    if (memory == nullptr)
        Throw<std::logic_error>("ThrowingNodeStore: no memory backend");
    return std::make_unique<Backend>(
        *this, memory->createInstance(keyBytes, parameters, burstSize, scheduler, journal));
}

std::unique_ptr<Config>
ThrowingNodeStore::makeConfig() const
{
    auto cfg = jtx::envconfig();
    cfg->overwrite(Sections::kNodeDatabase, Keys::kType, getName());
    cfg->overwrite(Sections::kNodeDatabase, Keys::kPath, path_);
    cfg->overwrite(Sections::kNodeDatabase, Keys::kCacheAge, "0");
    return cfg;
}

}  // namespace xrpl::test
