#include <xrpl/shamap/SHAMapTreeNode.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/IntrusivePointer.h>  // IWYU pragma: keep
#include <xrpl/basics/SHAMapHash.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/detail/IntrusivePointer.ipp>  // IWYU pragma: keep
#include <xrpl/basics/safe_cast.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMapLeafNode.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace xrpl::tests {

namespace {

// A nonzero 32-byte key, used as the trailing tag of TXN+MD and AS nodes.
constexpr UInt256 kTag("b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");

// The hash a prefixed node is told to adopt.
SHAMapHash const kNodeHash{UInt256{1}};

// Size of the 32-byte tag at the end of a TXN+MD or AS node.
constexpr std::size_t kTagBytes = UInt256::kBytes;

/**
 * Check that a call throws exactly `Exception` with exactly `expectedMessage`.
 *
 * Several size checks throw std::runtime_error, so the type alone does not say
 * which check rejected the input; the message does.
 */
template <class Exception, class Callable>
testing::AssertionResult
throwsWithMessage(Callable const& call, std::string_view expectedMessage)
{
    try
    {
        call();
    }
    catch (Exception const& error)
    {
        if (expectedMessage == error.what())
            return testing::AssertionSuccess();

        return testing::AssertionFailure()
            << "threw \"" << error.what() << "\", expected \"" << expectedMessage << '"';
    }
    catch (std::exception const& error)
    {
        return testing::AssertionFailure() << "threw the wrong type: " << error.what();
    }

    return testing::AssertionFailure() << "did not throw";
}

// A payload of `size` bytes, filled with a nonzero byte.
[[nodiscard]] Blob
payload(std::size_t size)
{
    return Blob(size, 0x5a);
}

// A wire-format node: `data` followed by the one-byte node type.
[[nodiscard]] Blob
wireNode(Blob data, unsigned char type)
{
    Serializer s;
    s.addRaw(data);
    s.add8(type);
    return s.getData();
}

// A prefix-format node: the 4-byte big-endian hash prefix followed by `data`.
[[nodiscard]] Blob
prefixNode(HashPrefix prefix, Blob const& data)
{
    Serializer s;
    s.add32(safeCast<std::uint32_t>(prefix));
    s.addRaw(data);
    return s.getData();
}

// A TXN+MD or AS body: `itemBytes` bytes of item data followed by `tag`.
[[nodiscard]] Blob
taggedBody(std::size_t itemBytes, UInt256 const& tag = kTag)
{
    Serializer s;
    s.addRaw(payload(itemBytes));
    s.addBitString(tag);
    return s.getData();
}

}  // namespace

// makeFromPrefix rejects anything shorter than the 4-byte prefix.
TEST(SHAMapTreeNodeTest, make_from_prefix_short_node)
{
    for (std::size_t size = 0; size < 4; ++size)
    {
        Blob const raw = payload(size);
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); },
                "prefix: short node"))
            << "size " << size;
    }
}

// makeTransaction: fewer than kMinShaMapItemBytes of transaction data.
TEST(SHAMapTreeNodeTest, make_from_wire_short_transaction)
{
    for (std::size_t size = 0; size < kMinShaMapItemBytes; ++size)
    {
        Blob const raw = wireNode(payload(size), kWireTypeTransaction);
        std::string const expected = "Short TXN node: " + std::to_string(size) +
            " bytes (minimum " + std::to_string(kMinShaMapItemBytes) + " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "size " << size;
    }
}

TEST(SHAMapTreeNodeTest, make_from_prefix_short_transaction)
{
    for (std::size_t size = 0; size < kMinShaMapItemBytes; ++size)
    {
        Blob const raw = prefixNode(HashPrefix::TransactionId, payload(size));
        std::string const expected = "Short TXN node: " + std::to_string(size) +
            " bytes (minimum " + std::to_string(kMinShaMapItemBytes) + " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); }, expected))
            << "size " << size;
    }
}

// A transaction of exactly kMinShaMapItemBytes is accepted on both routes.
TEST(SHAMapTreeNodeTest, transaction_at_the_size_bound_is_accepted)
{
    Blob const body = payload(kMinShaMapItemBytes);

    Blob const wire = wireNode(body, kWireTypeTransaction);
    auto const fromWire = SHAMapTreeNode::makeFromWire(makeSlice(wire));
    ASSERT_TRUE(fromWire);
    EXPECT_EQ(fromWire->getType(), SHAMapNodeType::TnTransactionNm);

    Blob const prefix = prefixNode(HashPrefix::TransactionId, body);
    auto const fromPrefix = SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash);
    ASSERT_TRUE(fromPrefix);
    EXPECT_EQ(fromPrefix->getType(), SHAMapNodeType::TnTransactionNm);
    EXPECT_EQ(fromPrefix->getHash(), kNodeHash);
}

// makeTransactionWithMeta: too short to hold the trailing 32-byte tag.
TEST(SHAMapTreeNodeTest, make_from_wire_transaction_with_meta_shorter_than_tag)
{
    for (std::size_t size = 0; size < kTagBytes; ++size)
    {
        Blob const raw = wireNode(payload(size), kWireTypeTransactionWithMeta);
        std::string const expected = "Short TXN+MD node: " + std::to_string(size) +
            " bytes (minimum " + std::to_string(kTagBytes) + " required for tag)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "size " << size;
    }
}

TEST(SHAMapTreeNodeTest, make_from_prefix_transaction_with_meta_shorter_than_tag)
{
    for (std::size_t size = 0; size < kTagBytes; ++size)
    {
        Blob const raw = prefixNode(HashPrefix::TxNode, payload(size));
        std::string const expected = "Short TXN+MD node: " + std::to_string(size) +
            " bytes (minimum " + std::to_string(kTagBytes) + " required for tag)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); }, expected))
            << "size " << size;
    }
}

// makeTransactionWithMeta: the tag is present, but fewer than
// kMinShaMapItemBytes remain once it is removed.
TEST(SHAMapTreeNodeTest, make_from_wire_transaction_with_meta_short_after_tag_removal)
{
    for (std::size_t itemBytes = 0; itemBytes < kMinShaMapItemBytes; ++itemBytes)
    {
        Blob const raw = wireNode(taggedBody(itemBytes), kWireTypeTransactionWithMeta);
        std::string const expected = "Short TXN+MD node: " + std::to_string(itemBytes) +
            " bytes after tag removal (minimum " + std::to_string(kMinShaMapItemBytes) +
            " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "item bytes " << itemBytes;
    }
}

TEST(SHAMapTreeNodeTest, make_from_prefix_transaction_with_meta_short_after_tag_removal)
{
    for (std::size_t itemBytes = 0; itemBytes < kMinShaMapItemBytes; ++itemBytes)
    {
        Blob const raw = prefixNode(HashPrefix::TxNode, taggedBody(itemBytes));
        std::string const expected = "Short TXN+MD node: " + std::to_string(itemBytes) +
            " bytes after tag removal (minimum " + std::to_string(kMinShaMapItemBytes) +
            " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); }, expected))
            << "item bytes " << itemBytes;
    }
}

// A TXN+MD node with exactly kMinShaMapItemBytes after the tag is accepted,
// and the trailing tag becomes the item key.
TEST(SHAMapTreeNodeTest, transaction_with_meta_at_the_size_bound_is_accepted)
{
    Blob const body = taggedBody(kMinShaMapItemBytes);

    Blob const wire = wireNode(body, kWireTypeTransactionWithMeta);
    auto const fromWire = SHAMapTreeNode::makeFromWire(makeSlice(wire));
    ASSERT_TRUE(fromWire);
    ASSERT_EQ(fromWire->getType(), SHAMapNodeType::TnTransactionMd);
    EXPECT_EQ(static_cast<SHAMapLeafNode const&>(*fromWire).peekItem()->key(), kTag);
    EXPECT_EQ(
        static_cast<SHAMapLeafNode const&>(*fromWire).peekItem()->size(), kMinShaMapItemBytes);

    Blob const prefix = prefixNode(HashPrefix::TxNode, body);
    auto const fromPrefix = SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash);
    ASSERT_TRUE(fromPrefix);
    ASSERT_EQ(fromPrefix->getType(), SHAMapNodeType::TnTransactionMd);
    EXPECT_EQ(static_cast<SHAMapLeafNode const&>(*fromPrefix).peekItem()->key(), kTag);
    EXPECT_EQ(fromPrefix->getHash(), kNodeHash);
}

// makeAccountState: too short to hold the trailing 32-byte tag.
TEST(SHAMapTreeNodeTest, make_from_wire_account_state_shorter_than_tag)
{
    for (std::size_t size = 0; size < kTagBytes; ++size)
    {
        Blob const raw = wireNode(payload(size), kWireTypeAccountState);
        std::string const expected = "Short AS node: " + std::to_string(size) + " bytes (minimum " +
            std::to_string(kTagBytes) + " required for tag)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "size " << size;
    }
}

TEST(SHAMapTreeNodeTest, make_from_prefix_account_state_shorter_than_tag)
{
    for (std::size_t size = 0; size < kTagBytes; ++size)
    {
        Blob const raw = prefixNode(HashPrefix::LeafNode, payload(size));
        std::string const expected = "Short AS node: " + std::to_string(size) + " bytes (minimum " +
            std::to_string(kTagBytes) + " required for tag)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); }, expected))
            << "size " << size;
    }
}

// makeAccountState: the tag is present, but fewer than kMinShaMapItemBytes
// remain once it is removed.
TEST(SHAMapTreeNodeTest, make_from_wire_account_state_short_after_tag_removal)
{
    for (std::size_t itemBytes = 0; itemBytes < kMinShaMapItemBytes; ++itemBytes)
    {
        Blob const raw = wireNode(taggedBody(itemBytes), kWireTypeAccountState);
        std::string const expected = "Short AS node: " + std::to_string(itemBytes) +
            " bytes after tag removal (minimum " + std::to_string(kMinShaMapItemBytes) +
            " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "item bytes " << itemBytes;
    }
}

TEST(SHAMapTreeNodeTest, make_from_prefix_account_state_short_after_tag_removal)
{
    for (std::size_t itemBytes = 0; itemBytes < kMinShaMapItemBytes; ++itemBytes)
    {
        Blob const raw = prefixNode(HashPrefix::LeafNode, taggedBody(itemBytes));
        std::string const expected = "Short AS node: " + std::to_string(itemBytes) +
            " bytes after tag removal (minimum " + std::to_string(kMinShaMapItemBytes) +
            " required)";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(raw), kNodeHash); }, expected))
            << "item bytes " << itemBytes;
    }
}

// An AS node with exactly kMinShaMapItemBytes after a nonzero tag is accepted.
TEST(SHAMapTreeNodeTest, account_state_at_the_size_bound_is_accepted)
{
    Blob const body = taggedBody(kMinShaMapItemBytes);

    Blob const wire = wireNode(body, kWireTypeAccountState);
    auto const fromWire = SHAMapTreeNode::makeFromWire(makeSlice(wire));
    ASSERT_TRUE(fromWire);
    ASSERT_EQ(fromWire->getType(), SHAMapNodeType::TnAccountState);
    EXPECT_EQ(static_cast<SHAMapLeafNode const&>(*fromWire).peekItem()->key(), kTag);
    EXPECT_EQ(
        static_cast<SHAMapLeafNode const&>(*fromWire).peekItem()->size(), kMinShaMapItemBytes);

    Blob const prefix = prefixNode(HashPrefix::LeafNode, body);
    auto const fromPrefix = SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash);
    ASSERT_TRUE(fromPrefix);
    ASSERT_EQ(fromPrefix->getType(), SHAMapNodeType::TnAccountState);
    EXPECT_EQ(static_cast<SHAMapLeafNode const&>(*fromPrefix).peekItem()->key(), kTag);
    EXPECT_EQ(fromPrefix->getHash(), kNodeHash);
}

// An empty wire node yields no node rather than throwing.
TEST(SHAMapTreeNodeTest, make_from_wire_empty_returns_null)
{
    Blob const raw;
    EXPECT_FALSE(SHAMapTreeNode::makeFromWire(makeSlice(raw)));
}

// An account state node whose trailing tag is all zeroes is rejected, even
// when its size is valid.
TEST(SHAMapTreeNodeTest, account_state_with_zero_tag_is_rejected)
{
    Blob const body = taggedBody(kMinShaMapItemBytes, UInt256{});

    Blob const wire = wireNode(body, kWireTypeAccountState);
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromWire(makeSlice(wire)); }, "Invalid AS node"));

    Blob const prefix = prefixNode(HashPrefix::LeafNode, body);
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash); },
            "Invalid AS node"));
}

// makeFromWire rejects a trailing type byte it does not know.
TEST(SHAMapTreeNodeTest, make_from_wire_unknown_type)
{
    for (unsigned int type = 5; type <= 255; type += 50)
    {
        Blob const raw = wireNode(payload(64), static_cast<unsigned char>(type));
        std::string const expected = "wire: Unknown type (" + std::to_string(type) + ")";
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(raw)); }, expected))
            << "type " << type;
    }

    // A lone unknown type byte has no payload at all.
    Blob const lone{0xff};
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromWire(makeSlice(lone)); }, "wire: Unknown type (255)"));
}

// makeFromPrefix rejects a 4-byte prefix it does not know, including a node
// that is exactly the 4-byte prefix and nothing else.
TEST(SHAMapTreeNodeTest, make_from_prefix_unknown_type)
{
    auto const unknown = safeCast<std::underlying_type_t<HashPrefix>>(HashPrefix::LedgerMaster);
    std::string const expected = "prefix: unknown type (" + std::to_string(unknown) + ")";

    Blob const bare = prefixNode(HashPrefix::LedgerMaster, {});
    ASSERT_EQ(bare.size(), 4);
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(bare), kNodeHash); }, expected));

    Blob const withBody = prefixNode(HashPrefix::LedgerMaster, payload(64));
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(withBody), kNodeHash); }, expected));

    Blob const zeroes(4, 0);
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(zeroes), kNodeHash); },
            "prefix: unknown type (0)"));
}

// A full inner node is exactly 16 32-byte hashes (512 bytes). One byte less or
// one byte more is rejected on both routes.
TEST(SHAMapTreeNodeTest, full_inner_node_size_check)
{
    constexpr std::size_t kFullInnerBytes = 16 * UInt256::kBytes;

    for (std::size_t const size :
         {std::size_t{0},
          std::size_t{1},
          kFullInnerBytes - 1,
          kFullInnerBytes + 1,
          2 * kFullInnerBytes})
    {
        Blob const wire = wireNode(payload(size), kWireTypeInner);
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(wire)); }, "Invalid FI node"))
            << "size " << size;

        Blob const prefix = prefixNode(HashPrefix::InnerNode, payload(size));
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash); },
                "Invalid FI node"))
            << "size " << size;
    }

    Blob full(kFullInnerBytes, 0x5a);
    std::fill(full.end() - UInt256::kBytes, full.end(), 0);  // last branch empty

    Blob const wire = wireNode(full, kWireTypeInner);
    auto const fromWire = SHAMapTreeNode::makeFromWire(makeSlice(wire));
    ASSERT_TRUE(fromWire);
    EXPECT_EQ(fromWire->getType(), SHAMapNodeType::TnInner);

    Blob const prefix = prefixNode(HashPrefix::InnerNode, full);
    auto const fromPrefix = SHAMapTreeNode::makeFromPrefix(makeSlice(prefix), kNodeHash);
    ASSERT_TRUE(fromPrefix);
    EXPECT_EQ(fromPrefix->getType(), SHAMapNodeType::TnInner);
    EXPECT_EQ(fromPrefix->getHash(), kNodeHash);
}

// A compressed inner node is a sequence of 33-byte chunks (32-byte hash plus a
// one-byte branch), at most 16 chunks. Only the wire route has this type.
TEST(SHAMapTreeNodeTest, compressed_inner_node_size_check)
{
    constexpr std::size_t kChunkBytes = UInt256::kBytes + 1;
    constexpr std::size_t kMaxBytes = kChunkBytes * 16;

    for (std::size_t const size :
         {std::size_t{1},
          kChunkBytes - 1,
          kChunkBytes + 1,
          kMaxBytes - 1,
          kMaxBytes + 1,
          kMaxBytes + kChunkBytes})
    {
        Blob const wire = wireNode(payload(size), kWireTypeCompressedInner);
        EXPECT_TRUE(
            throwsWithMessage<std::runtime_error>(
                [&] { SHAMapTreeNode::makeFromWire(makeSlice(wire)); }, "Invalid CI node"))
            << "size " << size;
    }

    // Exactly 16 chunks, branches 0 through 15, is accepted.
    Serializer vs;
    for (unsigned char branch = 0; branch < 16; ++branch)
    {
        vs.addRaw(payload(UInt256::kBytes));
        vs.add8(branch);
    }
    Blob const valid = vs.getData();
    ASSERT_EQ(valid.size(), kMaxBytes);
    Blob const wire = wireNode(valid, kWireTypeCompressedInner);
    auto const node = SHAMapTreeNode::makeFromWire(makeSlice(wire));
    ASSERT_TRUE(node);
    EXPECT_EQ(node->getType(), SHAMapNodeType::TnInner);

    // A well-sized chunk whose branch number is 16 or more is rejected too.
    Serializer bs;
    bs.addRaw(payload(UInt256::kBytes));
    bs.add8(16);
    Blob const badBranch = bs.getData();
    Blob const badWire = wireNode(badBranch, kWireTypeCompressedInner);
    EXPECT_TRUE(
        throwsWithMessage<std::runtime_error>(
            [&] { SHAMapTreeNode::makeFromWire(makeSlice(badWire)); }, "invalid CI node"));
}

}  // namespace xrpl::tests
