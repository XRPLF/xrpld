#include <xrpld/app/misc/ValidatorKeys.h>

#include <xrpld/core/Config.h>

#include <xrpl/basics/base64.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/config/Constants.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/server/Manifest.h>

#include <format>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace xrpl {

namespace {

[[noreturn]] void
invalidToken(std::string_view reason)
{
    Throw<std::runtime_error>(std::format("Invalid [{}]: {}", Sections::kValidatorToken, reason));
}

}  // namespace

ValidatorKeys::ValidatorKeys(Manifest manifest, SecretKey const& secretKey)
    : manifest_(std::move(manifest))
    , secretKey_(secretKey)
    , manifestID_(calcManifestID(manifest_.masterKey))
{
    XRPL_ASSERT(
        manifest_.signingKey.has_value(),
        "xrpl::ValidatorKeys::ValidatorKeys : manifest names a signing key");
}

std::optional<ValidatorKeys>
loadValidatorKeys(Config const& config)
{
    if (!config.exists(Sections::kValidatorToken))
        return std::nullopt;

    auto const token = loadValidatorToken(config.section(Sections::kValidatorToken).lines());
    if (!token)
        invalidToken("the token is malformed");

    auto manifest = deserializeManifest(base64Decode(token->manifest));
    if (!manifest)
        invalidToken("the manifest is malformed");

    if (manifest->revoked() || !manifest->signingKey)
        invalidToken("the manifest revokes the validator's keys");

    if (!manifest->verify())
        invalidToken("the manifest is not signed properly");

    // Validations and proposals can only be signed with a secp256k1 key.
    if (publicKeyType(*manifest->signingKey) != KeyType::Secp256k1)
        invalidToken("the signing key is not a secp256k1 key");

    if (derivePublicKey(KeyType::Secp256k1, token->validationSecret) != *manifest->signingKey)
        invalidToken("the secret key does not match the signing key in the manifest");

    return ValidatorKeys{std::move(*manifest), token->validationSecret};
}

}  // namespace xrpl
