#pragma once

#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/server/Manifest.h>

#include <optional>

namespace xrpl {

class Config;

/**
 * The keys a server validates with, as set in its configuration file.
 *
 * Only a server that is configured as a validator has one, so every instance
 * holds a manifest that names a signing key, and the secret key that matches
 * it.
 */
class ValidatorKeys
{
public:
    /**
     * @param manifest A manifest that names a signing key.
     * @param secretKey The secret key of that signing key.
     */
    ValidatorKeys(Manifest manifest, SecretKey const& secretKey);

    /**
     * The key that identifies the validator.
     */
    [[nodiscard]] PublicKey const&
    masterKey() const noexcept
    {
        return manifest_.masterKey;
    }

    /**
     * The key the validator signs validations and proposals with.
     */
    [[nodiscard]] PublicKey const&
    signingKey() const noexcept
    {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) checked in the constructor
        return *manifest_.signingKey;
    }

    [[nodiscard]] SecretKey const&
    secretKey() const noexcept
    {
        return secretKey_;
    }

    /**
     * The identifier derived from the master key.
     */
    [[nodiscard]] ManifestID const&
    manifestID() const noexcept
    {
        return manifestID_;
    }

    /**
     * The manifest that names the signing key.
     */
    [[nodiscard]] Manifest const&
    manifest() const noexcept
    {
        return manifest_;
    }

private:
    Manifest manifest_;
    SecretKey secretKey_;
    ManifestID manifestID_;
};

/**
 * Load the validator keys that a configuration specifies.
 *
 * @param config The configuration to read the validator token from.
 * @return The keys, or nothing if the server is not configured as a validator.
 * @throws std::runtime_error if the validator token cannot be used: it is
 *        malformed, its manifest is a revocation or is not signed properly, or
 *        its secret key does not match the signing key the manifest names.
 */
[[nodiscard]] std::optional<ValidatorKeys>
loadValidatorKeys(Config const& config);

}  // namespace xrpl
