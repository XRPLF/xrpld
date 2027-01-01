#include <xrpld/rpc/Context.h>
#include <xrpld/rpc/Role.h>

#include <xrpl/json/json_value.h>
#include <xrpl/json/json_writer.h>
#include <xrpl/protocol/ErrorCodes.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/server/NetworkOPs.h>

namespace xrpl {

json::Value
doServerInfo(rpc::JsonContext& context)
{
    bool counters = false;
    if (context.params.isMember(jss::counters))
    {
        if (!context.params[jss::counters].isBool())
            return rpc::expectedFieldError(jss::counters, "boolean");
        counters = context.params[jss::counters].asBool();
    }

    json::Value ret(json::ValueType::Object);

    ret[jss::info] = context.netOps.getServerInfo(true, context.role == Role::ADMIN, counters);

    return ret;
}

}  // namespace xrpl
