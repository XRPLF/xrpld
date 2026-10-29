#pragma once

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>

#include <cstdint>

namespace xrpl {

class Application;

// The most a transaction's Sequence may exceed its account's in the last closed ledger.
inline constexpr std::uint32_t kMaxSeqAhead = 10;

/**
 * The check a transaction gets when a node relays or batches it without applying it to its open
 * ledger: preflight, then a read-only preclaim against the last closed ledger (the account exists,
 * a Sequence not below the account's and at most kMaxSeqAhead above it or a TicketSequence that
 * passes the stock checks, a fee of at least the base fee that the fee payer's balance covers),
 * then a LastLedgerSequence not passed. The caller has already checked the signature.
 *
 * @return tesSUCCESS when the transaction passes, else the result that refuses it
 */
TER
checkWithoutApply(Application& app, STTx const& tx, beast::Journal j);

}  // namespace xrpl
