#include <xrpl/protocol/STPathSet.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/PathAsset.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/UintTypes.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

using namespace xrpl;

namespace {

using Type = STPathElementType;

// Where an attempt to construct an STPathSet from bytes ended. Every throw
// site involved, the constructor's own and SerialIter's, uses
// std::runtime_error, so the exception type cannot tell them apart. The
// message is classified once, in outcomeOf(), and the tests assert on this.
enum class Outcome {
    Ok,
    BadType,         // "bad path element: <0x..>"
    EmptyPath,       // "bad path element: empty path"
    MptAndCurrency,  // "bad path element: MPT and Currency"
    Underrun,        // SerialIter ran out of bytes
    Unrecognized,    // carries the constructor's prefix but is none of its three
};

std::ostream&
operator<<(std::ostream& os, Outcome outcome)
{
    switch (outcome)
    {
        case Outcome::Ok:
            return os << "Ok";
        case Outcome::BadType:
            return os << "BadType";
        case Outcome::EmptyPath:
            return os << "EmptyPath";
        case Outcome::MptAndCurrency:
            return os << "MptAndCurrency";
        case Outcome::Underrun:
            return os << "Underrun";
        case Outcome::Unrecognized:
            return os << "Unrecognized";
    }
    return os << "Outcome(" << std::to_underlying(outcome) << ")";
}

Outcome
outcomeOf(Blob const& wire)
{
    SerialIter sit{wire.data(), wire.size()};
    try
    {
        STPathSet const set{sit, sfPaths};
        return Outcome::Ok;
    }
    catch (std::runtime_error const& e)
    {
        std::string_view const what{e.what()};

        // The constructor's messages share a prefix. The two fixed ones are
        // matched exactly. An unknown type bit reports the offending byte, so
        // only the part before the byte is matched.
        if (what == "bad path element: empty path")
            return Outcome::EmptyPath;
        if (what == "bad path element: MPT and Currency")
            return Outcome::MptAndCurrency;
        if (what.starts_with("bad path element: <"))
            return Outcome::BadType;
        if (what.starts_with("bad path element"))
            return Outcome::Unrecognized;

        // Anything else came from SerialIter. Its wording belongs to another
        // component and is deliberately not matched.
        return Outcome::Underrun;
    }
}

// Constructs from the whole of `wire`, which must be consumed exactly. A throw
// propagates and fails the calling test.
STPathSet
parseAll(Blob const& wire)
{
    SerialIter sit{wire.data(), wire.size()};
    STPathSet set{sit, sfPaths};
    EXPECT_TRUE(sit.empty()) << sit.getBytesLeft() << " bytes left unread";
    return set;
}

Blob
serialize(STPathSet const& set)
{
    Serializer s;
    set.add(s);
    return s.peekData();
}

// A type as the byte it occupies on the wire, and the reverse.
std::uint8_t
toByte(Type type)
{
    return std::to_underlying(type);
}

Type
toType(std::uint8_t byte)
{
    return static_cast<Type>(byte);
}

// True when every bit of `flags` is set in `type`.
bool
has(Type type, Type flags)
{
    return (type & flags) == flags;
}

template <class T>
T
filled(std::uint8_t byte)
{
    T value;
    std::fill(value.begin(), value.end(), byte);
    return value;
}

// For writing a wire image out by hand, one field at a time.
void
appendType(Blob& wire, Type type)
{
    wire.push_back(toByte(type));
}

template <class T>
void
appendValue(Blob& wire, T const& value)
{
    wire.insert(wire.end(), value.begin(), value.end());
}

// Well-formed elements are built with the constructor the parser itself uses,
// so type_ is derived from the values in the same way on both sides.

// Type::Account.
STPathElement
accountHop(std::uint8_t fill)
{
    return STPathElement{filled<AccountID>(fill), PathAsset{}, AccountID{}, false};
}

// Type::Currency or Type::Mpt according to `asset`, with Type::Issuer when
// `issuer` is nonzero.
STPathElement
offerHop(PathAsset const& asset, AccountID const& issuer = AccountID{})
{
    return STPathElement{AccountID{}, asset, issuer, true};
}

STPath
path(std::initializer_list<STPathElement> elements)
{
    return STPath{std::vector<STPathElement>(elements)};
}

// Named sfPaths because add() asserts on the field's type.
STPathSet
pathSet(std::initializer_list<STPath> paths)
{
    STPathSet set{sfPaths};
    for (auto const& p : paths)
        set.pushBack(p);
    return set;
}

// One path holding one currency hop, as add() writes it:
// Type::Currency, the currency, Type::None.
// This is the input the single-byte mutation tests start from.
Blob
currencyHopWire()
{
    return serialize(pathSet({path({offerHop(filled<Currency>(0xC1))})}));
}

// Three paths of different lengths that between them use every payload kind.
STPathSet
threePaths()
{
    return pathSet({
        path({accountHop(0xA1), offerHop(filled<Currency>(0xC1), filled<AccountID>(0x11))}),
        path({offerHop(filled<MPTID>(0xD1))}),
        path({accountHop(0xA2), accountHop(0xA3), offerHop(xrpCurrency())}),
    });
}

}  // namespace

//------------------------------------------------------------------------------
// Layout
//
// These two inputs are assembled by hand. Everything further down takes its
// input from add(), and add() and the constructor could both transpose two
// fields and still agree with each other. Each field has its own fill byte so
// that a transposition shows up in the getters.

TEST(STPathSet, reads_account_then_currency_then_issuer)
{
    auto const account = filled<AccountID>(0xA1);
    auto const currency = filled<Currency>(0xC1);
    auto const issuer = filled<AccountID>(0x11);

    Blob wire;
    appendType(wire, Type::Account | Type::Currency | Type::Issuer);
    appendValue(wire, account);
    appendValue(wire, currency);
    appendValue(wire, issuer);
    appendType(wire, Type::None);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);

    auto const& element = parsed[0][0];
    EXPECT_EQ(element.getNodeType(), Type::Account | Type::Currency | Type::Issuer);
    EXPECT_EQ(element.getAccountID(), account);
    EXPECT_EQ(element.getPathAsset(), PathAsset{currency});
    EXPECT_EQ(element.getIssuerID(), issuer);

    // Holds add() to the same layout.
    EXPECT_EQ(serialize(parsed), wire);
}

TEST(STPathSet, reads_account_then_mpt_then_issuer)
{
    auto const account = filled<AccountID>(0xA1);
    auto const mpt = filled<MPTID>(0xD1);
    auto const issuer = filled<AccountID>(0x11);

    Blob wire;
    appendType(wire, Type::Account | Type::Mpt | Type::Issuer);
    appendValue(wire, account);
    appendValue(wire, mpt);
    appendValue(wire, issuer);
    appendType(wire, Type::None);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);

    auto const& element = parsed[0][0];
    EXPECT_EQ(element.getNodeType(), Type::Account | Type::Mpt | Type::Issuer);
    EXPECT_EQ(element.getAccountID(), account);
    EXPECT_EQ(element.getPathAsset(), PathAsset{mpt});
    EXPECT_EQ(element.getIssuerID(), issuer);

    EXPECT_EQ(serialize(parsed), wire);
}

//------------------------------------------------------------------------------
// Well-formed add() output
//
// The original and the parsed set are compared by serializing both, never
// with operator== or isEquivalent(): element equality looks at the account bit
// of type_ and nothing else in it, so it cannot see a type that came back
// different.

TEST(STPathSet, round_trips_an_account_hop)
{
    auto const wire = serialize(pathSet({path({accountHop(0xA1)})}));
    ASSERT_EQ(wire.size(), 1 + AccountID::size() + 1);
    ASSERT_EQ(toType(wire.front()), Type::Account);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);
    EXPECT_EQ(parsed[0][0].getNodeType(), Type::Account);
    EXPECT_EQ(parsed[0][0].getAccountID(), filled<AccountID>(0xA1));
    EXPECT_EQ(serialize(parsed), wire);
}

TEST(STPathSet, round_trips_a_currency_and_issuer_hop)
{
    auto const currency = filled<Currency>(0xC1);
    auto const issuer = filled<AccountID>(0x11);

    auto const wire = serialize(pathSet({path({offerHop(currency, issuer)})}));
    ASSERT_EQ(wire.size(), 1 + Currency::size() + AccountID::size() + 1);
    ASSERT_EQ(toType(wire.front()), Type::Currency | Type::Issuer);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);
    EXPECT_EQ(parsed[0][0].getNodeType(), Type::Currency | Type::Issuer);
    EXPECT_EQ(parsed[0][0].getPathAsset(), PathAsset{currency});
    EXPECT_EQ(parsed[0][0].getIssuerID(), issuer);
    EXPECT_EQ(serialize(parsed), wire);
}

TEST(STPathSet, round_trips_an_mpt_hop)
{
    auto const mpt = filled<MPTID>(0xD1);

    auto const wire = serialize(pathSet({path({offerHop(mpt)})}));
    ASSERT_EQ(wire.size(), 1 + MPTID::size() + 1);
    ASSERT_EQ(toType(wire.front()), Type::Mpt);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);
    EXPECT_EQ(parsed[0][0].getNodeType(), Type::Mpt);
    EXPECT_EQ(parsed[0][0].getPathAsset(), PathAsset{mpt});
    EXPECT_EQ(serialize(parsed), wire);
}

// A hop to XRP is a currency element whose value is all zeros. The currency
// bit has to survive even though the value alone would not set it.
TEST(STPathSet, round_trips_an_xrp_hop)
{
    auto const wire = serialize(pathSet({path({offerHop(xrpCurrency())})}));
    ASSERT_EQ(wire.size(), 1 + Currency::size() + 1);
    ASSERT_EQ(toType(wire.front()), Type::Currency);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);
    EXPECT_EQ(parsed[0][0].getNodeType(), Type::Currency);
    EXPECT_EQ(parsed[0][0].getPathAsset(), PathAsset{xrpCurrency()});
    EXPECT_EQ(serialize(parsed), wire);
}

TEST(STPathSet, round_trips_several_paths)
{
    auto const wire = serialize(threePaths());

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 3u);
    EXPECT_EQ(parsed[0].size(), 2u);
    EXPECT_EQ(parsed[1].size(), 1u);
    EXPECT_EQ(parsed[2].size(), 3u);
    EXPECT_EQ(serialize(parsed), wire);
}

// This constructor does not deduplicate; that is opt-in through
// DeduplicationTag.
TEST(STPathSet, keeps_duplicate_paths)
{
    auto const p = path({accountHop(0xA1)});
    auto const wire = serialize(pathSet({p, p}));

    auto const parsed = parseAll(wire);
    EXPECT_EQ(parsed.size(), 2u);
    EXPECT_EQ(serialize(parsed), wire);
}

// The constructor takes the iterator by reference so that the caller can carry
// on with whatever follows the path set. It has to consume its own terminator
// and nothing after it, even when what follows looks like more path data.
TEST(STPathSet, leaves_the_bytes_after_the_terminator_unread)
{
    auto const first = serialize(threePaths());
    auto const second = serialize(pathSet({path({accountHop(0xA4)})}));

    Blob wire = first;
    wire.insert(wire.end(), second.begin(), second.end());

    SerialIter sit{wire.data(), wire.size()};

    STPathSet const one{sit, sfPaths};
    EXPECT_EQ(static_cast<std::size_t>(sit.getBytesLeft()), second.size());
    EXPECT_EQ(serialize(one), first);

    STPathSet const two{sit, sfPaths};
    EXPECT_TRUE(sit.empty());
    EXPECT_EQ(serialize(two), second);
}

//------------------------------------------------------------------------------
// Empty paths
//
// A path with no elements serializes to nothing at all, so add() writes these
// sets without complaint and the constructor is where they are caught.

// What add() writes for a set with no paths, and equally for a set whose only
// path is empty.
TEST(STPathSet, rejects_a_lone_terminator)
{
    auto const wire = serialize(STPathSet{sfPaths});
    ASSERT_EQ(wire, Blob{toByte(Type::None)});
    ASSERT_EQ(serialize(pathSet({STPath{}})), wire);

    EXPECT_EQ(outcomeOf(wire), Outcome::EmptyPath);
}

TEST(STPathSet, rejects_a_leading_empty_path)
{
    auto const wire = serialize(pathSet({STPath{}, path({accountHop(0xA1)})}));
    ASSERT_EQ(toType(wire.front()), Type::Boundary);

    EXPECT_EQ(outcomeOf(wire), Outcome::EmptyPath);
}

TEST(STPathSet, rejects_an_empty_path_between_two_others)
{
    auto const p = path({accountHop(0xA1)});
    auto const wire = serialize(pathSet({p, STPath{}, p}));

    EXPECT_EQ(outcomeOf(wire), Outcome::EmptyPath);
}

TEST(STPathSet, rejects_a_trailing_empty_path)
{
    auto const wire = serialize(pathSet({path({accountHop(0xA1)}), STPath{}}));
    ASSERT_GE(wire.size(), 2u);
    ASSERT_EQ(toType(wire[wire.size() - 2]), Type::Boundary);

    EXPECT_EQ(outcomeOf(wire), Outcome::EmptyPath);
}

//------------------------------------------------------------------------------
// One byte of add() output changed
//
// Only the first byte or the last byte is touched, so no test has to work out
// where an element starts.

// Each bit that no enumerator claims, set alongside a valid type.
TEST(STPathSet, rejects_a_type_with_an_unknown_bit)
{
    int tried = 0;

    for (int shift = 0; shift < std::numeric_limits<std::uint8_t>::digits; ++shift)
    {
        auto const bit = toType(static_cast<std::uint8_t>(1u << shift));
        if (has(Type::All, bit))
            continue;

        SCOPED_TRACE(testing::Message() << "bit " << shift);

        auto wire = currencyHopWire();
        ASSERT_EQ(toType(wire.front()), Type::Currency);
        wire.front() = toByte(Type::Currency | bit);

        EXPECT_EQ(outcomeOf(wire), Outcome::BadType);
        ++tried;
    }

    // Would be vacuous if every bit were claimed.
    EXPECT_GT(tried, 0);
}

// The payload is left in place, so the buffer is long enough for whichever
// asset the parser might have tried to read. The type alone is what is wrong.
TEST(STPathSet, rejects_a_type_with_both_currency_and_mpt)
{
    auto wire = currencyHopWire();
    ASSERT_EQ(toType(wire.front()), Type::Currency);
    wire.front() = toByte(Type::Currency | Type::Mpt);

    EXPECT_EQ(outcomeOf(wire), Outcome::MptAndCurrency);
}

// A currency and a terminator are on the wire, and the type now asks for an
// MPT issuance ID, which is longer than the two together.
TEST(STPathSet, rejects_an_mpt_type_over_a_currency_payload)
{
    ASSERT_GT(MPTID::size(), Currency::size() + 1);

    auto wire = currencyHopWire();
    ASSERT_EQ(toType(wire.front()), Type::Currency);
    wire.front() = toByte(Type::Mpt);

    EXPECT_EQ(outcomeOf(wire), Outcome::Underrun);
}

TEST(STPathSet, rejects_a_missing_terminator)
{
    auto wire = currencyHopWire();
    ASSERT_EQ(toType(wire.back()), Type::None);
    wire.pop_back();

    EXPECT_EQ(outcomeOf(wire), Outcome::Underrun);
}

// The last byte now announces an account that is not there.
TEST(STPathSet, rejects_a_type_with_no_payload_behind_it)
{
    auto wire = currencyHopWire();
    ASSERT_EQ(toType(wire.back()), Type::None);
    wire.back() = toByte(Type::Account);

    EXPECT_EQ(outcomeOf(wire), Outcome::Underrun);
}

//------------------------------------------------------------------------------
// Sweeps

// The terminator is the last byte add() writes, and a prefix parses exactly
// as the whole does up to the point where it stops. So every strict prefix,
// the empty buffer included, must run out of bytes rather than end cleanly or
// fail one of the constructor's own checks.
TEST(STPathSet, rejects_every_strict_prefix)
{
    auto const wire = serialize(threePaths());
    ASSERT_EQ(outcomeOf(wire), Outcome::Ok);

    for (std::size_t n = 0; n < wire.size(); ++n)
    {
        SCOPED_TRACE(testing::Message() << "first " << n << " of " << wire.size() << " bytes");

        Blob const prefix(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(n));
        EXPECT_EQ(outcomeOf(prefix), Outcome::Underrun);
    }
}

// Every value a byte can hold, as the first type of the input.
TEST(STPathSet, classifies_every_type_byte)
{
    // Room for the largest payload there is, and for the terminator that has
    // to follow it.
    auto const largestPayload = AccountID::size() + MPTID::size() + AccountID::size();

    for (unsigned byte = 0; byte <= std::numeric_limits<std::uint8_t>::max(); ++byte)
    {
        SCOPED_TRACE(testing::Message() << "type byte " << byte);

        auto const type = toType(static_cast<std::uint8_t>(byte));

        // Everything after the type is Type::None, which as payload reads as a
        // zero value and as a type ends the set.
        Blob wire(1 + largestPayload + 1, toByte(Type::None));
        wire.front() = toByte(type);

        auto const outcome = outcomeOf(wire);

        if (type == Type::None || type == Type::Boundary)
        {
            // A terminator or a boundary, with no element before it.
            EXPECT_EQ(outcome, Outcome::EmptyPath);
        }
        else if ((type & ~Type::All) != Type::None)
        {
            EXPECT_EQ(outcome, Outcome::BadType);
        }
        else if (has(type, Type::Currency | Type::Mpt))
        {
            EXPECT_EQ(outcome, Outcome::MptAndCurrency);
        }
        else
        {
            ASSERT_EQ(outcome, Outcome::Ok);

            // Each bit accounts for one value of a fixed size, and the parser
            // must stop on the terminator straight after the last of them.
            std::size_t payload = 0;
            if (has(type, Type::Account))
                payload += AccountID::size();
            if (has(type, Type::Currency))
                payload += Currency::size();
            if (has(type, Type::Mpt))
                payload += MPTID::size();
            if (has(type, Type::Issuer))
                payload += AccountID::size();

            SerialIter sit{makeSlice(wire)};
            STPathSet const set{sit, sfPaths};
            auto const consumed = wire.size() - static_cast<std::size_t>(sit.getBytesLeft());
            EXPECT_EQ(consumed, 1 + payload + 1);
        }
    }
}

//------------------------------------------------------------------------------
// Current behavior, pinned
//
// The constructor does not keep the type it read. It rebuilds the element from
// the values, and the account and issuer bits are set only for nonzero values.
// An element typed as an account whose ID is all zeros therefore comes back
// with no type at all, and the set it belongs to no longer serializes to
// something this constructor accepts.
//
// Remove this test if that is changed on purpose.
TEST(STPathSet, drops_the_account_bit_of_a_zero_account)
{
    STPathElement const zeroAccount{Type::Account, AccountID{}, PathAsset{}, AccountID{}};

    auto const wire = serialize(pathSet({path({zeroAccount})}));
    ASSERT_EQ(wire.size(), 1 + AccountID::size() + 1);
    ASSERT_EQ(toType(wire.front()), Type::Account);

    auto const parsed = parseAll(wire);
    ASSERT_EQ(parsed.size(), 1u);
    ASSERT_EQ(parsed[0].size(), 1u);
    EXPECT_EQ(parsed[0][0].getNodeType(), Type::None);

    auto const again = serialize(parsed);
    EXPECT_NE(again, wire);
    EXPECT_EQ(outcomeOf(again), Outcome::EmptyPath);
}
