// Copyright (c) 2019 Dev Null Productions

#include <xrpld/app/main/Application.h>
#include <xrpld/rpc/Context.h>

#include <xrpl/basics/base64.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/ErrorCodes.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/protocol/tokens.h>

namespace xrpl {
json::Value
doValidatorInfo(rpc::JsonContext& context)
{
    // return error if not configured as validator
    auto const validationPK = context.app.getValidationPublicKey();
    if (!validationPK)
        return rpc::notValidatorError();

    json::Value ret;

    ret[jss::ephemeral_key] = toBase58(TokenType::NodePublic, *validationPK);

    // validationPK is the ephemeral key. Its manifest is no longer current if
    // a newer one has replaced or revoked the key since this server started.
    auto const mk = context.app.getValidatorManifests().getMasterKey(*validationPK);
    if (!mk)
        return ret;

    ret[jss::master_key] = toBase58(TokenType::NodePublic, *mk);

    if (auto const manifest = context.app.getValidatorManifests().getManifest(*mk))
        ret[jss::manifest] = base64Encode(*manifest);

    if (auto const seq = context.app.getValidatorManifests().getSequence(*mk))
        ret[jss::seq] = *seq;

    if (auto const domain = context.app.getValidatorManifests().getDomain(*mk))
        ret[jss::domain] = *domain;

    return ret;
}
}  // namespace xrpl
