#include <xrpld/overlay/CheckWithoutApply.h>

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/main/Application.h>

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/tx/Transactor.h>
#include <xrpl/tx/applySteps.h>

namespace xrpl {

TER
checkWithoutApply(Application& app, STTx const& tx, beast::Journal j)
{
    auto const closed = app.getLedgerMaster().getClosedLedger();
    auto const pf = preflight(app, closed->rules(), tx, TapNone, j);
    if (!isTesSuccess(pf.ter))
        return pf.ter;

    auto const sle = closed->read(keylet::account(tx.getAccountID(sfAccount)));
    if (!sle)
        return terNO_ACCOUNT;
    if (auto const ter = Transactor::checkSeqProxy(*closed, tx, j); !isTesSuccess(ter))
    {
        // A Sequence ahead of the account's may follow transactions no closed ledger holds yet.
        auto const seq = tx.getSeqProxy();
        if (ter != terPRE_SEQ || !seq.isSeq() ||
            seq.value() - sle->getFieldU32(sfSequence) > kMaxSeqAhead)
            return ter;
    }

    auto const baseFee = calculateBaseFee(*closed, tx);
    if (!baseFee)
        return baseFee.error();
    if (tx.getFieldAmount(sfFee).xrp() < *baseFee)
        return telINSUF_FEE_P;
    PreclaimContext const ctx(app, *closed, pf.ter, tx, TapNone, j);
    if (auto const ter = Transactor::checkFee(ctx, *baseFee); !isTesSuccess(ter))
    {
        // A closed ledger answers tecINSUFF_FEE where an open ledger answers terINSUF_FEE_B.
        return ter == tecINSUFF_FEE ? TER{terINSUF_FEE_B} : ter;
    }

    if (tx.isFieldPresent(sfLastLedgerSequence) &&
        tx.getFieldU32(sfLastLedgerSequence) <= closed->seq())
        return tefMAX_LEDGER;
    return tesSUCCESS;
}

}  // namespace xrpl
