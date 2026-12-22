#include <xrpl/ledger/entries/OfferEntry.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/helpers/AccountRootHelpers.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>  // IWYU pragma: keep
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/TER.h>

namespace xrpl {

template <typename ViewT>
TER
OfferEntry<ViewT>::removeFromLedger(EraseMode eraseMode)
    requires Base::kIsWritable
{
    if (!this->exists())
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::OfferEntry::removeFromLedger : entry does not exist");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    auto const offerIndex = this->key();
    auto const owner = this->sleRef().at(sfAccount);

    UInt256 const uDirectory = this->sleRef().at(sfBookDirectory);

    ApplyView& view = this->applyView();

    if (!view.dirRemove(keylet::ownerDir(owner), this->sleRef().at(sfOwnerNode), offerIndex, false))
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::OfferEntry::removeFromLedger : owner directory removal failed");
        JLOG(this->journal().fatal())
            << "OfferEntry::removeFromLedger: Unable to delete Offer from owner directory.";
        return tefBAD_LEDGER;
        // LCOV_EXCL_STOP
    }

    if (!view.dirRemove(keylet::page(uDirectory), this->sleRef().at(sfBookNode), offerIndex, false))
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::OfferEntry::removeFromLedger : book directory removal failed");
        JLOG(this->journal().fatal())
            << "OfferEntry::removeFromLedger: Unable to delete Offer from book directory.";
        return tefBAD_LEDGER;
        // LCOV_EXCL_STOP
    }

    if (this->sleRef().isFieldPresent(sfAdditionalBooks))
    {
        XRPL_ASSERT(
            this->sleRef().isFlag(lsfHybrid) && this->sleRef().isFieldPresent(sfDomainID),
            "xrpl::OfferEntry::removeFromLedger : should be a hybrid domain offer");

        auto const& additionalBookDirs = this->sleRef().getFieldArray(sfAdditionalBooks);

        for (auto const& bookDir : additionalBookDirs)
        {
            auto const& dirIndex = bookDir.at(sfBookDirectory);
            auto const& dirNode = bookDir.at(sfBookNode);

            if (!view.dirRemove(keylet::page(dirIndex), dirNode, offerIndex, false))
            {
                // LCOV_EXCL_START
                UNREACHABLE(
                    "xrpl::OfferEntry::removeFromLedger : additional book directory removal "
                    "failed");
                JLOG(this->journal().fatal()) << "OfferEntry::removeFromLedger: Unable to delete "
                                                 "Offer from additional book directory.";
                return tefBAD_LEDGER;
                // LCOV_EXCL_STOP
            }
        }
    }

    decreaseOwnerCountForObject(view, owner, this->mutableRawSle(), 1, this->journal());

    this->eraseFromView(eraseMode);

    return tesSUCCESS;
}

template <typename ViewT>
TER
OfferEntry<ViewT>::removeFromDomainBook()
    requires Base::kIsWritable
{
    XRPL_ASSERT(this->exists(), "xrpl::OfferEntry::removeFromDomainBook : valid offer");
    if (!this->exists())
        return tefINTERNAL;  // LCOV_EXCL_LINE

    auto& sle = this->sleRef();

    // A malformed hybrid offer can reach here from a domain book walk.
    if (!sle.isFlag(lsfHybrid) || !sle.isFieldPresent(sfDomainID) ||
        !sle.isFieldPresent(sfAdditionalBooks) || sle.getFieldArray(sfAdditionalBooks).size() != 1)
    {
        return tefINTERNAL;
    }

    if (!this->applyView().dirRemove(
            keylet::page(sle.getFieldH256(sfBookDirectory)),
            sle.getFieldU64(sfBookNode),
            this->key(),
            false))
    {
        return tefBAD_LEDGER;  // LCOV_EXCL_LINE
    }

    STObject const openBook = sle.getFieldArray(sfAdditionalBooks)[0];
    sle.setFieldH256(sfBookDirectory, openBook.getFieldH256(sfBookDirectory));
    sle.setFieldU64(sfBookNode, openBook.getFieldU64(sfBookNode));
    sle.makeFieldAbsent(sfAdditionalBooks);
    sle.makeFieldAbsent(sfDomainID);
    sle.clearFlag(lsfHybrid);
    this->updateInView();

    return tesSUCCESS;
}

template <typename ViewT>
TER
OfferEntry<ViewT>::moveToOpenBook()
    requires Base::kIsWritable
{
    if (!this->exists() || !this->sleRef().isFlag(lsfHybrid) ||
        !this->sleRef().isFieldPresent(sfDomainID))
    {
        return tesSUCCESS;
    }

    return removeFromDomainBook();
}

template class OfferEntry<ReadView>;
template class OfferEntry<ApplyView>;

}  // namespace xrpl
