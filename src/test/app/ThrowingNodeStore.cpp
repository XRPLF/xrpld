#include <test/app/ThrowingNodeStore.h>

#include <test/jtx/envconfig.h>

#include <xrpld/core/Config.h>

#include <xrpl/config/Constants.h>

#include <memory>

namespace xrpl::test {

std::unique_ptr<Config>
ThrowingNodeStore::makeConfig() const
{
    auto config = jtx::envconfig();
    config->overwrite(Sections::kNodeDatabase, Keys::kType, getName());
    config->overwrite(Sections::kNodeDatabase, Keys::kPath, path_);
    config->overwrite(Sections::kNodeDatabase, Keys::kCacheAge, "0");
    return config;
}

}  // namespace xrpl::test
