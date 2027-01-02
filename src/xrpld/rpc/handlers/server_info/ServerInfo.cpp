#include <xrpld/rpc/Context.h>
#include <xrpld/rpc/Role.h>
#include <xrpld/rpc/detail/RPCHelpers.h>

#include <xrpl/json/json_value.h>
#include <xrpl/json/json_writer.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/server/NetworkOPs.h>

namespace xrpl {

json::Value
doServerInfo(rpc::JsonContext& context)
{
    auto const counters = rpc::readOptionalBoolField(context.params, jss::counters);
    if (!counters)
        return counters.error();

    json::Value ret(json::ValueType::Object);

    ret[jss::info] = context.netOps.getServerInfo(true, context.role == Role::ADMIN, *counters);

    return ret;
}

}  // namespace xrpl
