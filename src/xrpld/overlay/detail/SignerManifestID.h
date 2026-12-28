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
 * @param masterKeyOf Returns the master key for a public key, or the key
 *        itself if no master key is known for it. Called only when
 *        trustedMaster is unset.
 * @return The signer's identifier.
 */
template <class MasterKeyOf>
[[nodiscard]] ManifestID
signerManifestID(
    PublicKey const& signer,
    std::optional<PublicKey> const& trustedMaster,
    MasterKeyOf&& masterKeyOf)
{
    return calcManifestID(
        trustedMaster ? *trustedMaster : std::forward<MasterKeyOf>(masterKeyOf)(signer));
}

}  // namespace xrpl
