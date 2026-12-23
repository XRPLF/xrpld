#include <test/app/ThrowingNodeStore.h>

#include <test/jtx/envconfig.h>

#include <xrpld/core/Config.h>

#include <xrpl/config/Constants.h>

#include <memory>

namespace xrpl::test {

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
