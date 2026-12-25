#include <xrpl/ledger/entries/TransactionProposalEntry.h>

#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>

#include <gtest/gtest.h>

#include <cstdint>

namespace xrpl::test {

TEST(TransactionProposalEntryTests, constructors)
{
    EntryTestEnv e;

    expectKeylet<TransactionProposalEntry>(
        e,
        keylet::txProposal(e.alice.id(), 5u),
        "txProposal(target, ticketSequence)",
        e.alice.id(),
        std::uint32_t{5});

    // The key depends on both the target account and the ticket sequence.
    expectKeylet<TransactionProposalEntry>(
        e,
        keylet::txProposal(e.bob.id(), 5u),
        "txProposal(other target, ticketSequence)",
        e.bob.id(),
        std::uint32_t{5});
    expectKeylet<TransactionProposalEntry>(
        e,
        keylet::txProposal(e.alice.id(), 6u),
        "txProposal(target, other ticketSequence)",
        e.alice.id(),
        std::uint32_t{6});

    // TransactionProposalEntry has no (UInt256, view) constructor, so reach
    // the inherited keylet constructor with keylet::txProposal(UInt256).
    Keylet const byKey = keylet::txProposal(e.someID());
    expectKeylet<TransactionProposalEntry>(e, byKey, "keylet txProposal(UInt256)", byKey);
}

}  // namespace xrpl::test
