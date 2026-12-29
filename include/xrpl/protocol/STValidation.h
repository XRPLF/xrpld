#pragma once

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/SOTemplate.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/tokens.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace xrpl {

// Validation flags

// This is a full (as opposed to a partial) validation
constexpr std::uint32_t kVfFullValidation = 0x00000001;

// The signature is fully canonical
constexpr std::uint32_t kVfFullyCanonicalSig = 0x80000000;

class STValidation final : public STObject, public CountedObject<STValidation>
{
    bool trusted_ = false;

    /**
     * Determines the validity of the signature in this validation; unseated
     * optional if we haven't yet checked it, a boolean otherwise.
     */
    mutable std::optional<bool> valid_;

    /**
     * The public key associated with the key used to sign this validation
     */
    PublicKey const signingPubKey_;

    ManifestID const manifestID_;  ///< The ID of the validator that issued this validation.

    NetClock::TimePoint seenTime_;

public:
    /**
     * @struct DeserializeOptions
     * @brief Options controlling deserialization of a STValidation.

     * @var DeserializeOptions::checkSignature
     * Whether to verify the data was signed properly
     */
    struct DeserializeOptions
    {
        bool checkSignature;
    };

    /**
     * Construct a STValidation from a peer from serialized data.
     *
     * @param sit Iterator over serialized data
     * @param lookupManifestID Invocable with signature
     *                        ManifestID(PublicKey const&)
     *                     used to find the ManifestID of the validator whose
     *                     manifest names the public key that signed the
     *                     validation.
     * @param options Options controlling deserialization
     *
     * @note Throws if the object is not valid. This includes fields that are
     *       not in canonical order: xrpld always serializes validations in
     *       canonical order, so other orders come only from a faulty or
     *       malicious peer. Rejecting them also keeps a validation's raw bytes,
     *       and so its suppression key, unique.
     */
    template <class LookupManifestID>
    STValidation(SerialIter& sit, LookupManifestID&& lookupManifestID, DeserializeOptions options);

    /**
     * Deserialize a validation from a peer, if a manifest identifies its signer.
     *
     * The signature is not checked.
     *
     * @param sit Iterator over serialized data
     * @param lookupManifestID Invocable with signature
     *                        std::optional<ManifestID>(PublicKey const&)
     *                     used to find the ManifestID of the validator whose
     *                     manifest names the public key that signed the
     *                     validation. It returns nothing if there is no such
     *                     manifest.
     * @return The validation, or nothing if the lookup finds no ManifestID for
     *         its signer. Such a validation cannot be attributed to a
     *         validator, so it never becomes a STValidation.
     *
     * @note Throws if the object is not valid, as the deserializing
     *       constructor does.
     */
    template <class LookupManifestID>
    [[nodiscard]] static std::optional<STValidation>
    deserialize(SerialIter& sit, LookupManifestID&& lookupManifestID);

    /**
     * Construct, sign and trust a new STValidation issued by this node.
     *
     * @param signTime When the validation is signed
     * @param publicKey The current signing public key
     * @param secretKey The current signing secret key
     * @param manifestID ID corresponding to node's public master key
     * @param f callback function to "fill" the validation with necessary data
     */
    template <typename F>
    STValidation(
        NetClock::TimePoint signTime,
        PublicKey const& pk,
        SecretKey const& sk,
        ManifestID const& manifestID,
        F&& f);

    // Hash of the validated ledger
    [[nodiscard]] UInt256
    getLedgerHash() const;

    // Hash of consensus transaction set used to generate ledger
    [[nodiscard]] UInt256
    getConsensusHash() const;

    [[nodiscard]] NetClock::TimePoint
    getSignTime() const;

    [[nodiscard]] NetClock::TimePoint
    getSeenTime() const noexcept;

    [[nodiscard]] PublicKey const&
    getSignerPublic() const noexcept;

    [[nodiscard]] ManifestID const&
    getManifestID() const noexcept;

    /**
     * Whether this validation carries a good signature.
     *
     * Reports false if the signature cannot be checked at all, so a caller
     * cannot tell that apart from a bad signature. Either way the validation is
     * unusable, and the reason is logged. Only a computed answer is remembered.
     */
    [[nodiscard]] bool
    isValid() const noexcept;

    [[nodiscard]] bool
    isFull() const noexcept;

    [[nodiscard]] bool
    isTrusted() const noexcept;

    [[nodiscard]] UInt256
    getSigningHash() const;

    void
    setTrusted();

    void
    setUntrusted();

    void
    setSeen(NetClock::TimePoint s);

    [[nodiscard]] Blob
    getSerialized() const;

    [[nodiscard]] Blob
    getSignature() const;

    [[nodiscard]] std::string
    render() const
    {
        std::stringstream ss;
        ss << "validation: " << " ledger_hash: " << getLedgerHash()
           << " consensus_hash: " << getConsensusHash()
           << " sign_time: " << to_string(getSignTime())
           << " seen_time: " << to_string(getSeenTime())
           << " signer_public_key: " << getSignerPublic() << " node_id: " << getManifestID()
           << " is_valid: " << isValid() << " is_full: " << isFull()
           << " is_trusted: " << isTrusted() << " signing_hash: " << getSigningHash()
           << " base58: " << toBase58(TokenType::NodePublic, getSignerPublic());
        return ss.str();
    }

private:
    static SOTemplate const&
    validationFormat();

    /**
     * Deserializes a validation and applies the validation format to it.
     *
     * @param sit The serialized validation
     * @return The deserialized object
     *
     * @note Throws if the object is not valid, including if its fields are not
     *       in canonical order
     */
    static STObject
    deserializeInCanonicalOrder(SerialIter& sit);

    /**
     * The public key a deserialized validation names as its signer.
     *
     * @note Throws if it is not a secp256k1 public key
     */
    static PublicKey
    signingKeyOf(STObject const& obj);

    /**
     * Adopts a validation that deserializeInCanonicalOrder returned.
     */
    STValidation(STObject&& obj, PublicKey const& signingKey, ManifestID const& manifestID);

    STBase*
    copy(std::size_t n, void* buf) const override;
    STBase*
    move(std::size_t n, void* buf) override;

    friend class detail::STVar;
};

template <class LookupManifestID>
STValidation::STValidation(
    SerialIter& sit,
    LookupManifestID&& lookupManifestID,
    DeserializeOptions options)
    : STObject(deserializeInCanonicalOrder(sit))
    , signingPubKey_(signingKeyOf(*this))
    , manifestID_(std::forward<LookupManifestID>(lookupManifestID)(signingPubKey_))
{
    if (options.checkSignature && !isValid())
    {
        JLOG(debugLog().error()) << "Invalid signature in validation: "
                                 << getJson(JsonOptions::Values::None);
        Throw<std::runtime_error>("Invalid signature in validation");
    }

    XRPL_ASSERT(
        manifestID_.isNonZero(), "xrpl::STValidation::STValidation(SerialIter) : nonzero node");
}

template <class LookupManifestID>
std::optional<STValidation>
STValidation::deserialize(SerialIter& sit, LookupManifestID&& lookupManifestID)
{
    STObject obj = deserializeInCanonicalOrder(sit);
    PublicKey const signingKey = signingKeyOf(obj);

    std::optional<ManifestID> const manifestID =
        std::forward<LookupManifestID>(lookupManifestID)(signingKey);

    if (!manifestID)
        return std::nullopt;

    return STValidation{std::move(obj), signingKey, *manifestID};
}

/**
 * Construct, sign and trust a new STValidation issued by this node.
 *
 * @param signTime When the validation is signed
 * @param publicKey The current signing public key
 * @param secretKey The current signing secret key
 * @param manifestID ID corresponding to node's public master key
 * @param f callback function to "fill" the validation with necessary data
 */
template <typename F>
STValidation::STValidation(
    NetClock::TimePoint signTime,
    PublicKey const& pk,
    SecretKey const& sk,
    ManifestID const& manifestID,
    F&& f)
    : STObject(validationFormat(), sfValidation)
    , signingPubKey_(pk)
    , manifestID_(manifestID)
    , seenTime_(signTime)
{
    XRPL_ASSERT(
        manifestID_.isNonZero(),
        "xrpl::STValidation::STValidation(PublicKey, SecretKey) : nonzero "
        "node");

    // First, set our own public key:
    if (publicKeyType(pk) != KeyType::Secp256k1)
        logicError("We can only use secp256k1 keys for signing validations");

    setFieldVL(sfSigningPubKey, pk.slice());
    setFieldU32(sfSigningTime, signTime.time_since_epoch().count());

    // Perform additional initialization
    f(*this);

    // Finally, sign the validation and mark it as trusted:
    setFlag(kVfFullyCanonicalSig);
    setFieldVL(sfSignature, signDigest(pk, sk, getSigningHash()));
    setTrusted();

    // Check to ensure that all required fields are present.
    for (auto const& e : validationFormat())
    {
        if (e.style() == SoeRequired && !isFieldPresent(e.sField()))
            logicError("Required field '" + e.sField().getName() + "' missing from validation.");
    }

    // We just signed this, so it should be valid.
    valid_ = true;
}

inline PublicKey const&
STValidation::getSignerPublic() const noexcept
{
    return signingPubKey_;
}

inline ManifestID const&
STValidation::getManifestID() const noexcept
{
    return manifestID_;
}

inline bool
STValidation::isTrusted() const noexcept
{
    return trusted_;
}

inline void
STValidation::setTrusted()
{
    trusted_ = true;
}

inline void
STValidation::setUntrusted()
{
    trusted_ = false;
}

inline void
STValidation::setSeen(NetClock::TimePoint s)
{
    seenTime_ = s;
}

}  // namespace xrpl
