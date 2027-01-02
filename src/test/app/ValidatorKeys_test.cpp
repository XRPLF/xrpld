#include <test/jtx/envconfig.h>
#include <test/unit_test/utils.h>

#include <xrpld/app/misc/ValidatorKeys.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/base64.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/config/Constants.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STInteger.h>  // IWYU pragma: keep
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/tokens.h>
#include <xrpl/server/Manifest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace xrpl::test {

class ValidatorKeys_test : public beast::unit_test::Suite
{
    // Used with [validation_token]
    std::string const tokenSecretStr_ = "paQmjZ37pKKPMrgadBLsuf9ab7Y7EUNzh27LQrZqoexpAs31nJi";

    std::vector<std::string> const tokenBlob_ = {
        "    eyJ2YWxpZGF0aW9uX3NlY3JldF9rZXkiOiI5ZWQ0NWY4NjYyNDFjYzE4YTI3NDdiNT\n",
        " \tQzODdjMDYyNTkwNzk3MmY0ZTcxOTAyMzFmYWE5Mzc0NTdmYTlkYWY2IiwibWFuaWZl     \n",
        "\tc3QiOiJKQUFBQUFGeEllMUZ0d21pbXZHdEgyaUNjTUpxQzlnVkZLaWxHZncxL3ZDeE\n",
        "\t hYWExwbGMyR25NaEFrRTFhZ3FYeEJ3RHdEYklENk9NU1l1TTBGREFscEFnTms4U0tG\t  \t\n",
        "bjdNTzJmZGtjd1JRSWhBT25ndTlzQUtxWFlvdUorbDJWMFcrc0FPa1ZCK1pSUzZQU2\n",
        "hsSkFmVXNYZkFpQnNWSkdlc2FhZE9KYy9hQVpva1MxdnltR21WcmxIUEtXWDNZeXd1\n",
        "NmluOEhBU1FLUHVnQkQ2N2tNYVJGR3ZtcEFUSGxHS0pkdkRGbFdQWXk1QXFEZWRGdj\n",
        "VUSmEydzBpMjFlcTNNWXl3TFZKWm5GT3I3QzBrdzJBaVR6U0NqSXpkaXRROD0ifQ==\n",
    };

    std::string const tokenManifest_ =
        "JAAAAAFxIe1FtwmimvGtH2iCcMJqC9gVFKilGfw1/vCxHXXLplc2GnMhAkE1agqXxBwD"
        "wDbID6OMSYuM0FDAlpAgNk8SKFn7MO2fdkcwRQIhAOngu9sAKqXYouJ+l2V0W+sAOkVB"
        "+ZRS6PShlJAfUsXfAiBsVJGesaadOJc/aAZokS1vymGmVrlHPKWX3Yywu6in8HASQKPu"
        "gBD67kMaRFGvmpATHlGKJdvDFlWPYy5AqDedFv5TJa2w0i21eq3MYywLVJZnFOr7C0kw"
        "2AiTzSCjIzditQ8=";

    // Manifest does not match private key
    std::vector<std::string> const invalidTokenBlob_ = {
        "eyJtYW5pZmVzdCI6IkpBQUFBQVZ4SWUyOVVBdzViZFJudHJ1elVkREk4aDNGV1JWZl\n",
        "k3SXVIaUlKQUhJd3MxdzZzM01oQWtsa1VXQWR2RnFRVGRlSEpvS1pNY0hlS0RzOExo\n",
        "b3d3bDlHOEdkVGNJbmFka1l3UkFJZ0h2Q01lQU1aSzlqQnV2aFhlaFRLRzVDQ3BBR1\n",
        "k0bGtvZHRXYW84UGhzR3NDSUREVTA1d1c3bWNiMjlVNkMvTHBpZmgvakZPRGhFR21i\n",
        "NWF6dTJMVHlqL1pjQkpBbitmNGhtQTQ0U0tYbGtTTUFqak1rSWRyR1Rxa21SNjBzVG\n",
        "JaTjZOOUYwdk9UV3VYcUZ6eDFoSGIyL0RqWElVZXhDVGlITEcxTG9UdUp1eXdXbk55\n",
        "RFE9PSIsInZhbGlkYXRpb25fc2VjcmV0X2tleSI6IjkyRDhCNDBGMzYwMTc5MTkwMU\n",
        "MzQTUzMzI3NzBDMkUwMTA4MDI0NTZFOEM2QkI0NEQ0N0FFREQ0NzJGMDQ2RkYifQ==\n",
    };

    // The value of a [validator_token] section that holds the given manifest
    // and secret key.
    static std::string
    makeToken(std::string const& manifest, SecretKey const& secretKey)
    {
        json::Value token{json::ValueType::Object};
        token["manifest"] = base64Encode(manifest);
        token["validation_secret_key"] = strHex(secretKey);
        return base64Encode(to_string(token));
    }

    // Expect loading the validator keys to fail for the given reason.
    void
    expectInvalid(Config const& config, std::string_view reason)
    {
        try
        {
            (void)loadValidatorKeys(config);
            fail(std::string{"loaded a token where "} + std::string{reason});
        }
        catch (std::runtime_error const& e)
        {
            BEAST_EXPECT(std::string_view{e.what()}.contains(reason));
        }
    }

public:
    void
    run() override
    {
        // Keys when using [validation_token]
        auto const tokenSecretKey =
            // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
            *parseBase58<SecretKey>(TokenType::NodePrivate, tokenSecretStr_);

        auto const tokenPublicKey = derivePublicKey(KeyType::Secp256k1, tokenSecretKey);

        auto const m = deserializeManifest(base64Decode(tokenManifest_));
        if (BEAST_EXPECT(m); !m.has_value())
            return;

        {
            // No config -> not a validator
            Config const c;
            BEAST_EXPECT(!loadValidatorKeys(c));
        }

        {
            // validator token
            Config c;
            c.section(Sections::kValidatorToken).append(tokenBlob_);
            auto const k = loadValidatorKeys(c);

            if (BEAST_EXPECT(k); k.has_value())
            {
                BEAST_EXPECT(k->masterKey() == m->masterKey);
                BEAST_EXPECT(k->signingKey() == tokenPublicKey);
                BEAST_EXPECT(test::equal(k->secretKey(), tokenSecretKey));
                BEAST_EXPECT(k->manifestID() == calcManifestID(m->masterKey));
                BEAST_EXPECT(k->manifest().serialized == m->serialized);
                BEAST_EXPECT(k->manifest().sequence == m->sequence);
            }
        }

        {
            // invalid validator token
            Config c;
            c.section(Sections::kValidatorToken).append("badtoken");
            expectInvalid(c, "the token is malformed");
        }

        {
            // Token manifest and private key must match
            Config c;
            c.section(Sections::kValidatorToken).append(invalidTokenBlob_);
            expectInvalid(c, "the secret key does not match");
        }

        auto const credentials = test::jtx::validatorCredentials();
        auto const manifest = base64Decode(credentials.manifest);

        {
            // The token the test harness builds is valid
            Config c;
            c.section(Sections::kValidatorToken).append(credentials.token);
            auto const k = loadValidatorKeys(c);

            if (BEAST_EXPECT(k); k.has_value())
            {
                BEAST_EXPECT(k->masterKey() == credentials.masterPublic);
                BEAST_EXPECT(k->signingKey() == credentials.signingPublic);
                BEAST_EXPECT(k->manifestID() == calcManifestID(credentials.masterPublic));
            }
        }

        {
            // The manifest must be well formed
            Config c;
            c.section(Sections::kValidatorToken)
                .append(makeToken("not a manifest", credentials.signingSecret));
            expectInvalid(c, "the manifest is malformed");
        }

        {
            // The manifest must be signed properly. The master signature is the
            // last field of a serialized manifest, so this corrupts it.
            auto corrupted = manifest;
            corrupted.back() ^= 0x01;

            Config c;
            c.section(Sections::kValidatorToken)
                .append(makeToken(corrupted, credentials.signingSecret));
            expectInvalid(c, "the manifest is not signed properly");
        }

        {
            // The manifest must not be a revocation
            STObject st(sfGeneric);
            st[sfSequence] = std::numeric_limits<std::uint32_t>::max();
            st[sfPublicKey] = credentials.masterPublic;
            sign(
                st,
                HashPrefix::Manifest,
                KeyType::Secp256k1,
                credentials.masterSecret,
                sfMasterSignature);
            Serializer s;
            st.add(s);

            Config c;
            c.section(Sections::kValidatorToken)
                .append(makeToken(
                    std::string(static_cast<char const*>(s.data()), s.size()),
                    credentials.signingSecret));
            expectInvalid(c, "the manifest revokes the validator's keys");
        }

        {
            // The signing key must be a secp256k1 key
            auto const signing = randomKeyPair(KeyType::Ed25519);

            STObject st(sfGeneric);
            st[sfSequence] = 1;
            st[sfPublicKey] = credentials.masterPublic;
            st[sfSigningPubKey] = signing.first;
            sign(st, HashPrefix::Manifest, KeyType::Ed25519, signing.second);
            sign(
                st,
                HashPrefix::Manifest,
                KeyType::Secp256k1,
                credentials.masterSecret,
                sfMasterSignature);
            Serializer s;
            st.add(s);

            Config c;
            c.section(Sections::kValidatorToken)
                .append(makeToken(
                    std::string(static_cast<char const*>(s.data()), s.size()), signing.second));
            expectInvalid(c, "the signing key is not a secp256k1 key");
        }
    }
};

BEAST_DEFINE_TESTSUITE(ValidatorKeys, app, xrpl);

}  // namespace xrpl::test
