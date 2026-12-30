#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/SignerUtils.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>
#include <test/jtx/batch.h>
#include <test/jtx/delegate.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/fee.h>
#include <test/jtx/flags.h>
#include <test/jtx/multisign.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/regkey.h>
#include <test/jtx/rpc.h>
#include <test/jtx/sig.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>

#include <xrpld/core/Config.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/tx/apply.h>
#include <xrpl/tx/applySteps.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

// QuantumRecover moves the authority of a secp256k1 or an ed25519 key over Owner to the sending
// account, by a proof of the seed of that key.
//
// The proofs are the files of src/tests/libxrpl/protocol/data, made by `recover-prove`
// (crates/recover/prover). A proof is bound to the network ID, Owner, Account and the sequence
// of the transaction, so each case uses the accounts and the sequence its proof was made for:
// network ID 0 and sequence 10.
class QuantumRecover_test : public beast::unit_test::Suite
{
    // The sequence that each proof is bound to.
    static constexpr std::uint32_t kProofSeq = 10;

    // The text that the submit handler returns for a transaction QuantumSunset refuses.
    static constexpr char const* kRetired =
        "fails local checks: Key type retired by QuantumSunset.";

    struct Accounts
    {
        // rHb9CJAWyB4rj91VRWn96DkukG4bwdtyTh: the secp256k1 key of the seed of "masterpassphrase".
        jtx::Account master{jtx::Account::kMaster};
        // rGWrZyQqhTp9Xu7G5Pkayo7bXjH4k4QYpf: the ed25519 key of the same seed.
        jtx::Account edMaster{"masterpassphrase", KeyType::Ed25519};
        // rPMh7Pi9ct699iZUTWaytJUoHcJ7cgyziK
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        // rhyKhUprSx9a4hNyaEkqnH6Si6Bz8rBt67
        jtx::Account nova{"nova", KeyType::Dilithium};
        // rshhxAoaNhfqzBupwXQZZ4AQ5FCcp9W1hx
        jtx::Account nova65{"nova65", KeyType::MLDSA65};
        // rLqWMec8mEryt5n8sp2kHkLhQjnzzBRV6z
        jtx::Account kate{"kate", KeyType::Dilithium};
        // rasxeegsWMwSA8t1Cgodo4ffp8DPpaVrQX: a signer only, and no case funds it. In the order
        // of the AccountIDs it is after nova and before edMaster, and kate is after edMaster.
        jtx::Account erin{"erin", KeyType::Dilithium};
    };

    // Whether `fund` gives edMaster an AccountRoot.
    enum class EdMaster : bool { NoAccount = false, Funded };

    // Owner master, Account nova: the proof names master.
    static constexpr char const* kSecp256k1Seed = "seed-proof-secp256k1.bin";
    // Owner bob, Account nova: the proof names edMaster.
    static constexpr char const* kEd25519Seed = "seed-proof-ed25519.bin";
    // Owner bob, Account nova, the sequence after kProofSeq: the proof names edMaster.
    static constexpr char const* kEd25519SeedNext = "seed-proof-ed25519-next.bin";
    // Owner edMaster, Account nova65: the proof names edMaster.
    static constexpr char const* kEd25519Secret = "seed-proof-ed25519-secret.bin";

    static Blob
    readProof(char const* name)
    {
        auto const path =
            std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "tests" /
            "libxrpl" / "protocol" / "data" / name;
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw std::runtime_error("cannot read " + path.string());
        return Blob(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    static json::Value
    recover(jtx::Account const& account, jtx::Account const& owner, Blob const& proof)
    {
        json::Value jv;
        jv[jss::TransactionType] = "QuantumRecover";
        jv[jss::Account] = account.human();
        jv[sfOwner.jsonName] = owner.human();
        jv[sfZKProof.jsonName] = strHex(proof);
        return jv;
    }

    // The fee of a QuantumRecover: one owner reserve.
    static jtx::Fee
    recoverFee(jtx::Env const& env)
    {
        return jtx::Fee(jtx::drops(env.current()->fees().increment));
    }

    // The accounts of the SignerList of `owner`, in the order of the ledger entry, as one text:
    // a failed comparison then prints the order that the ledger has.
    static std::string
    signerAccounts(jtx::Env const& env, jtx::Account const& owner)
    {
        std::string accounts;
        if (auto const sle = env.le(keylet::signerList(owner.id())))
        {
            for (auto const& entry : sle->getFieldArray(sfSignerEntries))
                accounts += toBase58(entry.at(sfAccount)) + " ";
        }
        return accounts;
    }

    // An Env without QuantumSunset, with each account funded but erin, and edMaster only for
    // EdMaster::Funded. The amendment retires the key of the master account, so no case funds
    // an account from it after it enables the amendment.
    Accounts
    fund(jtx::Env& env, EdMaster edMaster = EdMaster::Funded)
    {
        using namespace jtx;
        Accounts a;
        BEAST_EXPECTS(a.master.human() == "rHb9CJAWyB4rj91VRWn96DkukG4bwdtyTh", a.master.human());
        BEAST_EXPECTS(
            a.edMaster.human() == "rGWrZyQqhTp9Xu7G5Pkayo7bXjH4k4QYpf", a.edMaster.human());
        BEAST_EXPECTS(a.bob.human() == "rPMh7Pi9ct699iZUTWaytJUoHcJ7cgyziK", a.bob.human());
        BEAST_EXPECTS(a.nova.human() == "rhyKhUprSx9a4hNyaEkqnH6Si6Bz8rBt67", a.nova.human());
        BEAST_EXPECTS(a.nova65.human() == "rshhxAoaNhfqzBupwXQZZ4AQ5FCcp9W1hx", a.nova65.human());
        BEAST_EXPECTS(a.kate.human() == "rLqWMec8mEryt5n8sp2kHkLhQjnzzBRV6z", a.kate.human());
        BEAST_EXPECTS(a.erin.human() == "rasxeegsWMwSA8t1Cgodo4ffp8DPpaVrQX", a.erin.human());
        if (edMaster == EdMaster::Funded)
        {
            env.fund(XRP(10'000), a.edMaster);
        }
        else
        {
            // Env signs and looks up by AccountID, also for an account that is not in the ledger.
            env.memoize(a.edMaster);
        }
        env.fund(
            XRP(10'000), a.bob, a.carol, noripple(a.nova), noripple(a.nova65), noripple(a.kate));
        env.close();
        return a;
    }

    static void
    enableSunset(jtx::Env& env)
    {
        env.enableFeature(featureQuantumSunset);
        env.close();
    }

    // Send transactions of `account` until its next sequence is `seq`.
    bool
    advanceTo(jtx::Env& env, jtx::Account const& account, std::uint32_t seq)
    {
        using namespace jtx;
        while (env.seq(account) < seq)
            env(noop(account));
        return BEAST_EXPECTS(env.seq(account) == seq, std::to_string(env.seq(account)));
    }

    void
    testMasterRecovery()
    {
        using namespace jtx;
        testcase("the master key of Owner");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        env(signers(a.master, 1, {{a.kate, 1}}));
        env.close();
        auto const signerList = env.le(keylet::signerList(a.master.id()));
        if (!BEAST_EXPECT(signerList))
            return;

        enableSunset(env);
        env(pay(a.master, a.bob, XRP(1)), Rpc("invalidTransaction", kRetired));
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        auto const before = env.balance(a.nova);
        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)), recoverFee(env));
        env.close();

        // The fee is one owner reserve.
        env.require(Balance(a.nova, before - drops(env.current()->fees().increment)));

        auto const sle = env.le(a.master);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova.id());
        BEAST_EXPECT(sle->isFlag(lsfDisableMaster));

        // The SignerList of Owner does not change.
        auto const signerListAfter = env.le(keylet::signerList(a.master.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);

        // The key of the new account signs for Owner, and the retired key does not.
        auto const bobBefore = env.balance(a.bob);
        env(pay(a.master, a.bob, XRP(1)), Sig(a.nova));
        env.close();
        env.require(Balance(a.bob, bobBefore + XRP(1)));
        env(pay(a.master, a.bob, XRP(1)), Sig(a.master), Rpc("invalidTransaction", kRetired));

        // The same proof in a later transaction of the same account: the master key is disabled.
        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)),
            recoverFee(env),
            Ter(tefMASTER_DISABLED));
    }

    void
    testRegularKeyRecovery()
    {
        using namespace jtx;
        testcase("the regular key of Owner");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        env(regkey(a.bob, a.edMaster));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
        env.close();

        auto const sle = env.le(a.bob);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova.id());
        // The proof gave no authority over the master key of Owner.
        BEAST_EXPECT(!sle->isFlag(lsfDisableMaster));

        auto const before = env.balance(a.carol);
        env(pay(a.bob, a.carol, XRP(1)), Sig(a.nova));
        env.close();
        env.require(Balance(a.carol, before + XRP(1)));

        // The same proof in a later transaction: its account is no longer the regular key.
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tefBAD_AUTH));
    }

    void
    testEd25519SecretAndMLDSA65()
    {
        using namespace jtx;
        testcase("an ed25519 secret, and an ML-DSA-65 master key of Account");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        enableSunset(env);
        if (!advanceTo(env, a.nova65, kProofSeq))
            return;

        env(recover(a.nova65, a.edMaster, readProof(kEd25519Secret)), recoverFee(env));
        env.close();

        auto const sle = env.le(a.edMaster);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova65.id());
        BEAST_EXPECT(sle->isFlag(lsfDisableMaster));

        auto const before = env.balance(a.bob);
        env(pay(a.edMaster, a.bob, XRP(1)), Sig(a.nova65));
        env.close();
        env.require(Balance(a.bob, before + XRP(1)));
    }

    void
    testTicket()
    {
        using namespace jtx;
        testcase("a TicketSequence in the binding");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        enableSunset(env);
        // The TicketCreate has the sequence 9, so its ticket has the sequence 10.
        if (!advanceTo(env, a.nova, kProofSeq - 1))
            return;
        env(ticket::create(a.nova, 1));
        env.close();
        BEAST_EXPECTS(env.seq(a.nova) == kProofSeq + 1, std::to_string(env.seq(a.nova)));

        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)),
            ticket::Use(kProofSeq),
            recoverFee(env));
        env.close();

        auto const sle = env.le(a.master);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova.id());
    }

    void
    testMasterDisabled()
    {
        using namespace jtx;
        testcase("the master key of Owner is disabled");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        env(regkey(a.master, a.kate));
        env(fset(a.master, asfDisableMaster), Sig(a.master));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)),
            recoverFee(env),
            Ter(tefMASTER_DISABLED));
        env.close();

        auto const sle = env.le(a.master);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.kate.id());
    }

    // The authority is read when the transaction is applied. A SetRegularKey of Owner that is
    // applied before it in the same ledger takes the authority from the proven account.
    void
    testAuthorityChangedInTheSameLedger()
    {
        using namespace jtx;
        testcase("a SetRegularKey of Owner earlier in the same ledger");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        env(regkey(a.bob, a.edMaster));
        env(signers(a.bob, 1, {{a.kate, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        // preclaim reads the authority and accepts. The regular key of Owner then changes in
        // the view, and doApply reads the authority again and refuses.
        {
            OpenView overlay(&*env.closed());
            auto const jt =
                env.jt(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
            if (!BEAST_EXPECT(jt.stx))
                return;
            auto const pf = preflight(env.app(), overlay.rules(), *jt.stx, TapNone, env.journal);
            BEAST_EXPECTS(isTesSuccess(pf.ter), transToken(pf.ter));
            auto const pc = preclaim(pf, env.app(), overlay);
            BEAST_EXPECTS(isTesSuccess(pc.ter), transToken(pc.ter));

            auto const original = overlay.read(keylet::account(a.bob.id()));
            if (!BEAST_EXPECT(original))
                return;
            auto const changed = std::make_shared<SLE>(*original);
            changed->at(sfRegularKey) = a.kate.id();
            overlay.rawReplace(changed);

            auto const result = doApply(pc, env.app(), overlay);
            BEAST_EXPECTS(result.ter == tefBAD_AUTH, transToken(result.ter));
            BEAST_EXPECT(!result.applied);
            auto const after = overlay.read(keylet::account(a.bob.id()));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(after->at(~sfRegularKey) == a.kate.id());
        }

        env(regkey(a.bob, a.kate), Msig(a.kate), Fee(2 * env.current()->fees().base));
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tefBAD_AUTH));
        env.close();

        auto const sle = env.le(a.bob);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.kate.id());
    }

    // The seed of a signer with no AccountRoot is the whole control of its SignerEntry: the key
    // of its AccountID signs for the entry. Account takes that one entry.
    void
    testSignerRecovery()
    {
        using namespace jtx;
        testcase("a signer of Owner with no account");

        Env env{*this, testableAmendments()};
        auto const a = fund(env, EdMaster::NoAccount);
        // Only the entry of edMaster has a WalletLocator.
        UInt256 const locator{7};
        env(signers(a.bob, 2, {{a.edMaster, 1, locator}, {a.kate, 1}, {a.erin, 1}}));
        env.close();
        BEAST_EXPECTS(
            signerAccounts(env, a.bob) ==
                a.erin.human() + " " + a.edMaster.human() + " " + a.kate.human() + " ",
            signerAccounts(env, a.bob));

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.bob.id()));
        auto const owner = env.le(a.bob);
        if (!BEAST_EXPECT(signerList) || !BEAST_EXPECT(owner))
            return;
        BEAST_EXPECT(!env.le(a.edMaster));

        auto const before = env.balance(a.nova);
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
        env.close();

        // The fee is one owner reserve.
        env.require(Balance(a.nova, before - drops(env.current()->fees().increment)));

        // nova is before erin, and edMaster was after erin: the entry moves to the first place.
        BEAST_EXPECTS(
            signerAccounts(env, a.bob) ==
                a.nova.human() + " " + a.erin.human() + " " + a.kate.human() + " ",
            signerAccounts(env, a.bob));
        auto const signerListAfter = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        auto const& entries = signerList->getFieldArray(sfSignerEntries);
        auto const& entriesAfter = signerListAfter->getFieldArray(sfSignerEntries);
        if (!BEAST_EXPECTS(entriesAfter.size() == 3, std::to_string(entriesAfter.size())))
            return;
        // The entry keeps its weight and its WalletLocator.
        BEAST_EXPECTS(
            entriesAfter[0].at(sfSignerWeight) == 1,
            std::to_string(entriesAfter[0].at(sfSignerWeight)));
        BEAST_EXPECTS(
            entriesAfter[0].at(~sfWalletLocator) == locator,
            to_string(entriesAfter[0].at(~sfWalletLocator).value_or(UInt256{})));
        // Each other entry and each other field of the SignerList stay.
        BEAST_EXPECT(entriesAfter[1] == entries[0]);
        BEAST_EXPECT(entriesAfter[2] == entries[2]);
        BEAST_EXPECTS(
            signerListAfter->at(sfSignerQuorum) == 2,
            std::to_string(signerListAfter->at(sfSignerQuorum)));
        BEAST_EXPECTS(
            signerListAfter->at(sfSignerListID) == signerList->at(sfSignerListID),
            std::to_string(signerListAfter->at(sfSignerListID)));
        BEAST_EXPECTS(
            signerListAfter->at(sfOwnerNode) == signerList->at(sfOwnerNode),
            std::to_string(signerListAfter->at(sfOwnerNode)));
        BEAST_EXPECT(signerListAfter->isFlag(lsfOneOwnerCount));

        // One signer does not control Owner: its AccountRoot does not change.
        auto const ownerAfter = env.le(a.bob);
        if (!BEAST_EXPECT(ownerAfter))
            return;
        BEAST_EXPECT(*ownerAfter == *owner);
        BEAST_EXPECT(!ownerAfter->isFieldPresent(sfRegularKey));
        BEAST_EXPECT(!ownerAfter->isFlag(lsfDisableMaster));

        // The list signs for Owner with two post-quantum signers, and nova alone is below the
        // quorum.
        auto const base = env.current()->fees().base;
        auto const carolBefore = env.balance(a.carol);
        env(pay(a.bob, a.carol, XRP(1)), Msig(a.nova), Fee(2 * base), Ter(tefBAD_QUORUM));
        env(pay(a.bob, a.carol, XRP(1)), Msig(a.nova, a.kate), Fee(3 * base));
        env.close();
        env.require(Balance(a.carol, carolBefore + XRP(1)));

        // The same proof in a later transaction: its account is no longer a signer.
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tefBAD_AUTH));
    }

    // A signer with an AccountRoot signs by the keys of that account, so its seed gives no
    // authority over the entry. Its holder claims the account of the signer.
    void
    testFundedSigner()
    {
        using namespace jtx;
        testcase("a signer of Owner with an account");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        env(signers(a.bob, 2, {{a.edMaster, 1}, {a.kate, 1}, {a.erin, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq) || !advanceTo(env, a.nova65, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerList))
            return;

        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tefBAD_AUTH));
        env.close();

        // The recovery of edMaster itself is the case testEd25519SecretAndMLDSA65. The entry of
        // edMaster then signs with the regular key of edMaster.
        env(recover(a.nova65, a.edMaster, readProof(kEd25519Secret)), recoverFee(env));
        env.close();

        auto const signerListAfter = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);

        auto const carolBefore = env.balance(a.carol);
        env(pay(a.bob, a.carol, XRP(1)),
            Msig(Reg{a.edMaster, a.nova65}, a.kate),
            Fee(3 * env.current()->fees().base));
        env.close();
        env.require(Balance(a.carol, carolBefore + XRP(1)));
    }

    void
    testSignerDuplicate()
    {
        using namespace jtx;
        testcase("Account is a signer of Owner");

        Env env{*this, testableAmendments()};
        auto const a = fund(env, EdMaster::NoAccount);
        env(signers(a.bob, 2, {{a.edMaster, 1}, {a.nova, 1}, {a.kate, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerList))
            return;

        // The proof verifies, so the refusal takes the fee.
        auto const before = env.balance(a.nova);
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tecDUPLICATE));
        env.close();
        env.require(Balance(a.nova, before - drops(env.current()->fees().increment)));

        auto const signerListAfter = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);
    }

    // The proof names edMaster for Owner bob. A SignerList of another account with edMaster in
    // it gives the authority over that account, and the binding of the proof has Owner.
    void
    testSignerOfAnotherOwner()
    {
        using namespace jtx;
        testcase("the SignerList of another Owner");

        Env env{*this, testableAmendments()};
        auto const a = fund(env, EdMaster::NoAccount);
        env(signers(a.carol, 1, {{a.edMaster, 1}, {a.kate, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.carol.id()));
        if (!BEAST_EXPECT(signerList))
            return;
        auto const proof = readProof(kEd25519Seed);

        // bob has no SignerList: no authority, and no fee.
        env(recover(a.nova, a.bob, proof), recoverFee(env), Ter(tefBAD_AUTH));

        // carol has the entry: the authority holds, and the proof does not verify for Owner carol.
        auto const before = env.balance(a.nova);
        env(recover(a.nova, a.carol, proof), recoverFee(env), Ter(tecBAD_PROOF));
        env.close();
        env.require(Balance(a.nova, before - drops(env.current()->fees().increment)));

        auto const signerListAfter = env.le(keylet::signerList(a.carol.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);
    }

    // The authority of a signer and the entries of the SignerList are read when the transaction
    // is applied. A transaction that is applied before it in the same ledger can fund the signer
    // or put Account in the list.
    void
    testSignerChangedInTheSameLedger()
    {
        using namespace jtx;
        testcase("a Payment to the signer or a SignerListSet of Owner earlier in the same ledger");

        Env env{*this, testableAmendments()};
        auto const a = fund(env, EdMaster::NoAccount);
        env(signers(a.bob, 2, {{a.edMaster, 1}, {a.kate, 1}, {a.erin, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerList))
            return;
        auto const base = env.current()->fees().base;
        auto const jt = env.jt(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
        if (!BEAST_EXPECT(jt.stx))
            return;

        // preclaim reads the authority and accepts. A Payment then gives the signer an
        // AccountRoot in the view, and doApply reads the authority again and refuses.
        {
            OpenView overlay(&*env.closed());
            auto const pf = preflight(env.app(), overlay.rules(), *jt.stx, TapNone, env.journal);
            BEAST_EXPECTS(isTesSuccess(pf.ter), transToken(pf.ter));
            auto const pc = preclaim(pf, env.app(), overlay);
            BEAST_EXPECTS(isTesSuccess(pc.ter), transToken(pc.ter));

            auto const jtPayment = env.jt(pay(a.kate, a.edMaster, XRP(1'000)));
            if (!BEAST_EXPECT(jtPayment.stx))
                return;
            auto const paid = xrpl::apply(env.app(), overlay, *jtPayment.stx, TapNone, env.journal);
            BEAST_EXPECTS(isTesSuccess(paid.ter), transToken(paid.ter));
            BEAST_EXPECT(overlay.exists(keylet::account(a.edMaster.id())));

            auto const result = doApply(pc, env.app(), overlay);
            BEAST_EXPECTS(result.ter == tefBAD_AUTH, transToken(result.ter));
            BEAST_EXPECT(!result.applied);
            auto const after = overlay.read(keylet::signerList(a.bob.id()));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(*after == *signerList);
        }

        // preclaim finds no entry of Account and accepts. A SignerListSet of Owner then puts
        // Account in the list in the view, and doApply reads the entries again and refuses.
        {
            OpenView overlay(&*env.closed());
            auto const pf = preflight(env.app(), overlay.rules(), *jt.stx, TapNone, env.journal);
            BEAST_EXPECTS(isTesSuccess(pf.ter), transToken(pf.ter));
            auto const pc = preclaim(pf, env.app(), overlay);
            BEAST_EXPECTS(isTesSuccess(pc.ter), transToken(pc.ter));

            // erin has no AccountRoot, and its own key signs for its entry.
            auto const jtListSet = env.jt(
                signers(a.bob, 2, {{a.edMaster, 1}, {a.nova, 1}, {a.kate, 1}}),
                Msig(a.kate, a.erin),
                Fee(3 * base));
            if (!BEAST_EXPECT(jtListSet.stx))
                return;
            auto const listSet =
                xrpl::apply(env.app(), overlay, *jtListSet.stx, TapNone, env.journal);
            BEAST_EXPECTS(isTesSuccess(listSet.ter), transToken(listSet.ter));
            auto const changed = overlay.read(keylet::signerList(a.bob.id()));
            if (!BEAST_EXPECT(changed))
                return;

            auto const result = doApply(pc, env.app(), overlay);
            BEAST_EXPECTS(result.ter == tecDUPLICATE, transToken(result.ter));
            BEAST_EXPECT(result.applied);
            auto const after = overlay.read(keylet::signerList(a.bob.id()));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(*after == *changed);
        }

        // In the open ledger of the server the Payment is applied first, and the recovery gets
        // the refusal of the authority.
        env(pay(a.kate, a.edMaster, XRP(1'000)));
        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env), Ter(tefBAD_AUTH));
        env.close();

        auto const signerListAfter = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);
    }

    // The order of the authorities is fixed: the regular key is before the signer.
    void
    testRegularKeyAndSigner()
    {
        using namespace jtx;
        testcase("the regular key of Owner is also a signer of Owner");

        Env env{*this, testableAmendments()};
        auto const a = fund(env, EdMaster::NoAccount);
        env(regkey(a.bob, a.edMaster));
        env(signers(a.bob, 2, {{a.edMaster, 1}, {a.kate, 1}, {a.erin, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const signerList = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerList))
            return;

        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
        env.close();

        auto const sle = env.le(a.bob);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova.id());
        BEAST_EXPECT(!sle->isFlag(lsfDisableMaster));

        // The entry of edMaster stays.
        auto const signerListAfter = env.le(keylet::signerList(a.bob.id()));
        if (!BEAST_EXPECT(signerListAfter))
            return;
        BEAST_EXPECT(*signerListAfter == *signerList);

        // A second proof of the same seed, for the next sequence of Account: edMaster is no
        // longer the regular key of Owner, so the signer authority holds and Account takes the
        // entry.
        BEAST_EXPECTS(env.seq(a.nova) == kProofSeq + 1, std::to_string(env.seq(a.nova)));
        env(recover(a.nova, a.bob, readProof(kEd25519SeedNext)), recoverFee(env));
        env.close();
        BEAST_EXPECTS(
            signerAccounts(env, a.bob) ==
                a.nova.human() + " " + a.erin.human() + " " + a.kate.human() + " ",
            signerAccounts(env, a.bob));
        auto const sleAfter = env.le(a.bob);
        if (!BEAST_EXPECT(sleAfter))
            return;
        BEAST_EXPECT(sleAfter->at(~sfRegularKey) == a.nova.id());
    }

    // The master key of Owner is disabled, and its regular key is the control of the account.
    void
    testRegularKeyRecoveryWithMasterDisabled()
    {
        using namespace jtx;
        testcase("the regular key of Owner, with the master key of Owner disabled");

        Env env{*this, testableAmendments()};
        // edMaster has an AccountRoot here. The regular key authority does not read it.
        auto const a = fund(env);
        env(regkey(a.bob, a.edMaster));
        env(fset(a.bob, asfDisableMaster), Sig(a.bob));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        env(recover(a.nova, a.bob, readProof(kEd25519Seed)), recoverFee(env));
        env.close();

        auto const sle = env.le(a.bob);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->at(~sfRegularKey) == a.nova.id());
        BEAST_EXPECT(sle->isFlag(lsfDisableMaster));

        auto const before = env.balance(a.carol);
        env(pay(a.bob, a.carol, XRP(1)), Sig(a.nova));
        env.close();
        env.require(Balance(a.carol, before + XRP(1)));
    }

    void
    testRefusals()
    {
        using namespace jtx;
        testcase("refusals");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        Account const ghost{"ghost"};
        env(regkey(a.carol, a.kate));
        env(signers(a.nova, 1, {{a.kate, 1}}));
        env.close();

        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;
        env.close();

        auto const proof = readProof(kSecp256k1Seed);
        auto const fee = recoverFee(env);

        // The form of the transaction.
        env(recover(a.nova, a.nova, proof), fee, Ter(temMALFORMED));
        env(recover(a.nova, a.master, Blob{}), fee, Ter(temMALFORMED));
        env(recover(a.nova, a.master, Blob(kMaxRecoveryProofBytes + 1, 0)), fee, Ter(temMALFORMED));
        env(recover(a.nova, a.master, proof), delegate::As(a.kate), fee, Ter(temINVALID));

        // The fee is one owner reserve.
        env(recover(a.nova, a.master, proof), Ter(telINSUF_FEE_P));

        // The key that signs is one full post-quantum key, and it is the master key of Account.
        // A multi-signed transaction has an empty SigningPubKey.
        env(recover(a.nova, a.master, proof), Msig(a.kate), fee, Ter(temBAD_SIGNATURE));
        {
            // An account reference in the place of the key.
            auto const jt = env.jt(recover(a.nova, a.master, proof), fee);
            if (BEAST_EXPECT(jt.stx))
            {
                // Account::id returns a copy, so the two ends of the range are of one object.
                auto const id = a.nova.id();
                Blob reference(1 + id.size(), 0xF1);
                std::ranges::copy(id, reference.begin() + 1);
                STObject obj{*jt.stx};
                obj.setFieldVL(sfSigningPubKey, reference);
                STTx const tx{std::move(obj)};
                auto const result =
                    preflight(env.app(), env.current()->rules(), tx, TapNone, env.journal).ter;
                BEAST_EXPECTS(result == temBAD_SIGNATURE, transToken(result));
            }
        }
        {
            // A secp256k1 key: preflight1 refuses it before the transaction's own check.
            auto const jt = env.jt(recover(a.carol, a.master, proof), Sig(a.carol), fee);
            if (BEAST_EXPECT(jt.stx))
            {
                auto const result =
                    preflight(env.app(), env.current()->rules(), *jt.stx, TapNone, env.journal).ter;
                BEAST_EXPECTS(result == tefKEY_RETIRED, transToken(result));
            }
        }
        // carol has a secp256k1 master key and a post-quantum regular key. With the regular key
        // as the signer, the authority would go to the secp256k1 master key.
        env(recover(a.carol, a.master, proof), Sig(a.kate), fee, Ter(tefBAD_AUTH));

        // A batch inner transaction has no signing key.
        {
            auto const seq = env.seq(a.nova);
            env(batch::outer(a.nova, seq, batch::calcBatchFee(env, 0, 2), tfAllOrNothing),
                batch::Inner(recover(a.nova, a.master, proof), seq + 1),
                batch::Inner(pay(a.nova, a.kate, XRP(1)), seq + 2),
                Ter(temINVALID_INNER_BATCH));
        }

        // Owner does not exist.
        env(recover(a.kate, ghost, proof), fee, Ter(tecNO_TARGET));

        // Bytes that are not a proof.
        env(recover(a.kate, a.master, Blob(1'000, 0x5A)), fee, Ter(tecBAD_PROOF));

        // A composite receipt with no segment and one assumption receipt, which is such a
        // receipt again, as deep as the size limit allows: 20 bytes for each level.
        {
            Blob const level{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            Blob nested;
            nested.reserve(kMaxRecoveryProofBytes);
            while (nested.size() + level.size() <= kMaxRecoveryProofBytes)
                nested.insert(nested.end(), level.begin(), level.end());
            env(recover(a.kate, a.master, nested), fee, Ter(tecBAD_PROOF));
        }

        // A proof whose account has no authority over Owner: bob has no regular key.
        env(recover(a.kate, a.bob, readProof(kEd25519Seed)), fee, Ter(tefBAD_AUTH));

        // The owner's proof, copied into the transaction of another sender, pays the fee and
        // changes nothing.
        {
            auto const before = env.balance(a.kate);
            env(recover(a.kate, a.master, proof), fee, Ter(tecBAD_PROOF));
            env.close();
            env.require(Balance(a.kate, before - drops(env.current()->fees().increment)));
        }

        // The proof in a transaction of its account with a later sequence.
        BEAST_EXPECTS(env.seq(a.nova) == kProofSeq, std::to_string(env.seq(a.nova)));
        env(noop(a.nova));
        env(recover(a.nova, a.master, proof), fee, Ter(tecBAD_PROOF));
        env.close();

        auto const masterAfter = env.le(a.master);
        if (!BEAST_EXPECT(masterAfter))
            return;
        BEAST_EXPECT(!masterAfter->isFieldPresent(sfRegularKey));
        BEAST_EXPECT(!masterAfter->isFlag(lsfDisableMaster));
    }

    void
    testNetworkID()
    {
        using namespace jtx;
        testcase("another network ID");

        // The proof is bound to the network ID 0.
        Env env{
            *this,
            envconfig([](std::unique_ptr<Config> cfg) {
                cfg->networkId = 1025;
                return cfg;
            }),
            testableAmendments()};
        auto const a = fund(env);
        enableSunset(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)),
            recoverFee(env),
            Ter(tecBAD_PROOF));
        env.close();

        auto const sle = env.le(a.master);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(!sle->isFieldPresent(sfRegularKey));
    }

    void
    testDisabled()
    {
        using namespace jtx;
        testcase("disabled without QuantumSunset");

        Env env{*this, testableAmendments()};
        auto const a = fund(env);
        if (!advanceTo(env, a.nova, kProofSeq))
            return;

        env(recover(a.nova, a.master, readProof(kSecp256k1Seed)),
            recoverFee(env),
            Ter(temDISABLED));
        env.close();

        auto const sle = env.le(a.master);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(!sle->isFieldPresent(sfRegularKey));
        BEAST_EXPECT(!sle->isFlag(lsfDisableMaster));
    }

public:
    void
    run() override
    {
        testMasterRecovery();
        testRegularKeyRecovery();
        testEd25519SecretAndMLDSA65();
        testTicket();
        testMasterDisabled();
        testAuthorityChangedInTheSameLedger();
        testSignerRecovery();
        testFundedSigner();
        testSignerDuplicate();
        testSignerOfAnotherOwner();
        testSignerChangedInTheSameLedger();
        testRegularKeyAndSigner();
        testRegularKeyRecoveryWithMasterDisabled();
        testRefusals();
        testNetworkID();
        testDisabled();
    }
};

BEAST_DEFINE_TESTSUITE(QuantumRecover, app, xrpl);

}  // namespace xrpl::test
