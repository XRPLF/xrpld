#pragma once

#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/UintTypes.h>

#include <optional>
#include <utility>

namespace xrpl {

/**
 * Derives a message signer's identifier from its already-resolved trust status.
 *
 * A trusted signer's identifier is derived from its trusted master key, without
 * calling the master-key lookup. An untrusted signer's identifier is derived
 * from the master key that the master-key lookup returns for the signer.
 *
 * @param signer The public key that signed the message.
 * @param trustedMaster The signer's master key if the signer is trusted, unset
 *        otherwise.
 * @param masterKeyOf Returns the master key of the manifest that names a
 *        public key as its signing key, or nothing if there is no such
 *        manifest. Called only when trustedMaster is unset.
 * @return The signer's identifier, or nothing if no manifest identifies the
 *         signer.
 */
template <class MasterKeyOf>
[[nodiscard]] std::optional<ManifestID>
signerManifestID(
    PublicKey const& signer,
    std::optional<PublicKey> const& trustedMaster,
    MasterKeyOf&& masterKeyOf)
{
    if (trustedMaster)
        return calcManifestID(*trustedMaster);

    std::optional<PublicKey> const master = std::forward<MasterKeyOf>(masterKeyOf)(signer);
    if (!master)
        return std::nullopt;

    return calcManifestID(*master);
}

}  // namespace xrpl
