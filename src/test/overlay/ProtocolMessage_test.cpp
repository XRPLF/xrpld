#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/detail/MessageLimits.h>
#include <xrpld/overlay/detail/MessageRejection.h>
#include <xrpld/overlay/detail/ProtocolMessage.h>

#include <xrpl/beast/unit_test/suite.h>

#include <boost/asio/buffer.hpp>
#include <boost/system/errc.hpp>

#include <google/protobuf/message.h>

#include <xrpl.pb.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

class ProtocolMessage_test : public beast::unit_test::Suite
{
    struct TestHandler
    {
        bool compression = false;
        int beginCount = 0;
        int messageCount = 0;
        int endCount = 0;
        int rejectedCount = 0;
        std::optional<MessageRejection> lastRejection;
        int unknownCount = 0;
        std::uint16_t lastType = 0;
        std::string lastRawTransaction;

        [[nodiscard]] bool
        compressionEnabled() const
        {
            return compression;
        }

        void
        onMessageUnknown(std::uint16_t type, std::size_t)
        {
            ++unknownCount;
            lastType = type;
        }

        void
        onMessageRejected(std::uint16_t type, RejectedSize const&, MessageRejection rejection)
        {
            ++rejectedCount;
            lastRejection = rejection;
            lastType = type;
        }

        void
        onMessageBegin(
            std::uint16_t type,
            std::shared_ptr<::google::protobuf::Message> const&,
            std::size_t,
            std::size_t,
            bool)
        {
            ++beginCount;
            lastType = type;
        }

        template <class T>
        void
        onMessage(std::shared_ptr<T> const&)
        {
            ++messageCount;
        }

        void
        onMessage(std::shared_ptr<protocol::TMTransaction> const& m)
        {
            ++messageCount;
            lastRawTransaction = m->rawtransaction();
        }

        void
        onMessageEnd(std::uint16_t, std::shared_ptr<::google::protobuf::Message> const&)
        {
            ++endCount;
        }

        [[nodiscard]] static std::size_t
        maxManifestsMessageSize()
        {
            return std::numeric_limits<std::size_t>::max();
        }

        [[nodiscard]] static bool
        cluster()
        {
            return false;
        }
    };

    // Wire bytes: `type` (2 bytes) + unknown field tag (2 bytes) + length varint (2 bytes, as these
    // tests all use unknownFieldSize >= 128).
    static constexpr std::size_t kPingProtoOverheadWithUnknownLen = 6;
    static constexpr std::size_t kMinimumPingSizeWithEmptyUnknownField =
        compression::kHeaderBytes + kPingProtoOverheadWithUnknownLen;
    static constexpr std::size_t kMinimumPingSizeCompressedWithEmptyUnknownField =
        compression::kHeaderBytesCompressed + kPingProtoOverheadWithUnknownLen;

    static std::vector<std::uint8_t>
    makePingBuffer(std::size_t unknownFieldSize, bool compressed = false)
    {
        auto ping = protocol::TMPing{};
        ping.set_type(protocol::TMPing::ptPING);
        if (unknownFieldSize > 0)
        {
            ping.mutable_unknown_fields()->AddLengthDelimited(
                42, std::string(unknownFieldSize, 'A'));
        }

        if (!compressed)
        {
            auto m = Message{ping, protocol::mtPING};
            return m.getBuffer(compression::Compressed::Off);
        }

        // Message::compress() refuses to compress pings (mtPING is not in its
        // allow-list), so getBuffer(Compressed::On) would just return the
        // uncompressed bytes. Roll it by hand here to get a compressed
        // ping message on the wire.
        auto payload = std::string{};
        ping.SerializeToString(&payload);

        auto deflated = std::vector<std::uint8_t>{};
        auto const deflatedSize = compression::compress(
            payload.data(),
            payload.size(),
            [&](std::size_t sz) {
                deflated.resize(sz);
                return deflated.data();
            },
            compression::Algorithm::LZ4);
        deflated.resize(deflatedSize);

        auto const type = static_cast<std::uint16_t>(protocol::mtPING);
        auto buffer = std::vector<std::uint8_t>{};
        auto const pack = [&buffer](std::uint32_t value) {
            buffer.push_back(static_cast<std::uint8_t>((value >> 24) & 0x0F));
            buffer.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFF));
            buffer.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
            buffer.push_back(static_cast<std::uint8_t>(value & 0xFF));
        };

        pack(static_cast<std::uint32_t>(deflated.size()));  // compressed payload size
        buffer.push_back(static_cast<std::uint8_t>((type >> 8) & 0xFF));
        buffer.push_back(static_cast<std::uint8_t>(type & 0xFF));
        pack(static_cast<std::uint32_t>(payload.size()));  // uncompressed size
        buffer[0] |= static_cast<std::uint8_t>(compression::Algorithm::LZ4);

        buffer.insert(buffer.end(), deflated.begin(), deflated.end());
        return buffer;
    }

    static std::optional<std::size_t>
    declaredPingSize(std::vector<std::uint8_t> const& buffer)
    {
        auto ec = boost::system::error_code{};
        auto const seq = std::array<boost::asio::const_buffer, 1>{boost::asio::buffer(buffer)};
        if (auto const header = xrpl::detail::parseMessageHeader(ec, seq, buffer.size()))
        {
            return header->uncompressedSize + header->headerSize;
        }
        return std::nullopt;
    }

    static std::pair<std::size_t, boost::system::error_code>
    invoke(std::vector<std::uint8_t> const& buffer, TestHandler& handler)
    {
        auto const seq = std::array<boost::asio::const_buffer, 1>{boost::asio::buffer(buffer)};
        return invokeProtocolMessage(seq, handler);
    }

    void
    testOversizedPingRejected()
    {
        testcase("oversized ping rejected before dispatch");

        auto const runLocalTest = [&](std::size_t size, bool compressed = false) {
            auto const buffer = makePingBuffer(size, compressed);
            auto const declared = declaredPingSize(buffer);
            if (BEAST_EXPECT(declared.has_value()))
                BEAST_EXPECT(*declared > kMaximumPingMessageSize);
            BEAST_EXPECT(buffer.size() < kMaximumMessageSize);

            auto handler = TestHandler{};
            handler.compression = compressed;
            auto const [bytes, ec] = invoke(buffer, handler);

            BEAST_EXPECT(ec == make_error_code(boost::system::errc::message_size));
            BEAST_EXPECT(bytes == 0);
            BEAST_EXPECT(handler.beginCount == 0);
            BEAST_EXPECT(handler.messageCount == 0);
            BEAST_EXPECT(handler.endCount == 0);
        };
        // Just over the cap, and comfortably over it.
        runLocalTest(kMaximumPingMessageSize + 1 - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest((2 * kMaximumPingMessageSize) - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest(
            kMaximumPingMessageSize + 1 - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
        runLocalTest(
            (2 * kMaximumPingMessageSize) - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
    }

    void
    testOversizedPingRejectedFromHeaderAlone()
    {
        testcase("oversized ping rejected from header alone");

        auto const runLocalTest = [&](std::size_t size, bool compressed = false) {
            auto const full = makePingBuffer(size, compressed);
            auto const headerSize =
                compressed ? compression::kHeaderBytesCompressed : compression::kHeaderBytes;

            // Only the header has arrived; the declared payload is still in flight.
            auto const headerOnly =
                std::vector<std::uint8_t>{full.begin(), full.begin() + headerSize};
            BEAST_EXPECT(headerOnly.size() < full.size());

            auto handler = TestHandler{};
            handler.compression = compressed;
            auto const [bytes, ec] = invoke(headerOnly, handler);

            BEAST_EXPECT(ec == make_error_code(boost::system::errc::message_size));
            BEAST_EXPECT(bytes == 0);
            BEAST_EXPECT(handler.beginCount == 0);
            BEAST_EXPECT(handler.messageCount == 0);
            BEAST_EXPECT(handler.endCount == 0);
        };
        runLocalTest(kMaximumPingMessageSize + 1 - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest((2 * kMaximumPingMessageSize) - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest(
            kMaximumPingMessageSize + 1 - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
        runLocalTest(
            (2 * kMaximumPingMessageSize) - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
    }

    static protocol::TMGetTxBatches
    makeGetTxBatches(std::size_t digests)
    {
        protocol::TMGetTxBatches get;
        for (std::size_t i = 0; i < digests; ++i)
            get.add_digests(std::string(32, 'd'));
        return get;
    }

    // A framed message of a type withMessageType names reaches the handler's onMessage.
    void
    expectDispatched(::google::protobuf::Message const& message, protocol::MessageType type)
    {
        auto const buffer = Message{message, type}.getBuffer(compression::Compressed::Off);
        auto handler = TestHandler{};
        auto const [bytes, ec] = invoke(buffer, handler);

        BEAST_EXPECTS(!ec, ec.message());
        BEAST_EXPECTS(bytes == buffer.size(), std::to_string(bytes));
        BEAST_EXPECTS(handler.messageCount == 1, std::to_string(handler.messageCount));
        BEAST_EXPECTS(handler.unknownCount == 0, std::to_string(handler.unknownCount));
        BEAST_EXPECTS(handler.rejectedCount == 0, std::to_string(handler.rejectedCount));
        BEAST_EXPECTS(
            handler.lastType == static_cast<std::uint16_t>(type), std::to_string(handler.lastType));
    }

    void
    testTxBatchDispatched()
    {
        testcase("TMTxBatch dispatched");

        protocol::TMTxBatch batch;
        batch.set_authorkey(std::string(33, 'k'));
        batch.set_sequence(1);
        batch.set_ledgerseq(2);
        batch.add_transactions(std::string(200, 't'));
        batch.set_signature(std::string(70, 's'));
        expectDispatched(batch, protocol::mtTX_BATCH);
    }

    void
    testBatchAckDispatched()
    {
        testcase("TMBatchAck dispatched");

        protocol::TMBatchAck ack;
        ack.set_digest(std::string(32, 'd'));
        ack.set_validatorkey(std::string(33, 'k'));
        ack.set_signature(std::string(70, 's'));
        ack.set_ledgerseq(2);
        expectDispatched(ack, protocol::mtBATCH_ACK);
    }

    void
    testGetTxBatchesDispatched()
    {
        testcase("TMGetTxBatches of the most digests dispatched");

        expectDispatched(
            makeGetTxBatches(MessageLimitsBase::kMaxGetTxBatchDigests), protocol::mtGET_TX_BATCHES);
    }

    void
    testGetTxBatchesOverDigestLimitRejected()
    {
        testcase("TMGetTxBatches of one digest too many rejected");

        auto const buffer =
            Message{
                makeGetTxBatches(MessageLimitsBase::kMaxGetTxBatchDigests + 1),
                protocol::mtGET_TX_BATCHES}
                .getBuffer(compression::Compressed::Off);
        auto handler = TestHandler{};
        auto const [bytes, ec] = invoke(buffer, handler);

        BEAST_EXPECTS(!ec, ec.message());
        BEAST_EXPECTS(handler.messageCount == 0, std::to_string(handler.messageCount));
        BEAST_EXPECTS(handler.unknownCount == 0, std::to_string(handler.unknownCount));
        BEAST_EXPECTS(handler.rejectedCount == 1, std::to_string(handler.rejectedCount));
        BEAST_EXPECT(handler.lastRejection == MessageRejection::TooManyEntries);
    }

    void
    testNormalPingDispatched()
    {
        testcase("normal ping dispatched");

        auto const runLocalTest = [&](std::size_t size, bool compressed = false) {
            auto const buffer = makePingBuffer(size, compressed);
            auto const declared = declaredPingSize(buffer);
            if (BEAST_EXPECT(declared.has_value()))
                BEAST_EXPECT(*declared <= kMaximumPingMessageSize);

            auto handler = TestHandler{};
            handler.compression = compressed;
            auto const [bytes, ec] = invoke(buffer, handler);

            BEAST_EXPECT(!ec);
            BEAST_EXPECT(bytes == buffer.size());
            BEAST_EXPECT(handler.beginCount == 1);
            BEAST_EXPECT(handler.messageCount == 1);
            BEAST_EXPECT(handler.endCount == 1);
        };
        runLocalTest(0);
        runLocalTest(0, true);
    }

    void
    testPingWithSmallUnknownFieldDispatched()
    {
        testcase("ping with small unknown field still dispatched");

        auto const runLocalTest = [&](std::size_t size, bool compressed = false) {
            auto const buffer = makePingBuffer(size, compressed);
            auto const declared = declaredPingSize(buffer);
            if (BEAST_EXPECT(declared.has_value()))
                BEAST_EXPECT(*declared <= kMaximumPingMessageSize);

            auto handler = TestHandler{};
            handler.compression = compressed;
            auto const [bytes, ec] = invoke(buffer, handler);

            BEAST_EXPECT(!ec);
            BEAST_EXPECT(bytes == buffer.size());
            BEAST_EXPECT(handler.beginCount == 1);
            BEAST_EXPECT(handler.messageCount == 1);
            BEAST_EXPECT(handler.endCount == 1);
        };
        // Well under the cap, one byte under it, and exactly at it.
        runLocalTest((kMaximumPingMessageSize / 2) - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest(kMaximumPingMessageSize - 1 - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest(kMaximumPingMessageSize - kMinimumPingSizeWithEmptyUnknownField);
        runLocalTest(
            (kMaximumPingMessageSize / 2) - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
        runLocalTest(
            kMaximumPingMessageSize - 1 - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
        runLocalTest(
            kMaximumPingMessageSize - kMinimumPingSizeCompressedWithEmptyUnknownField, true);
    }

    void
    testBackToBackMessages()
    {
        testcase("back-to-back messages parse one at a time");

        auto const makeTx = [](char fill) {
            protocol::TMTransaction tx;
            tx.set_status(protocol::tsNEW);
            tx.set_rawtransaction(std::string(200, fill));
            return Message{tx, protocol::mtTRANSACTION}.getBuffer(compression::Compressed::Off);
        };
        auto const first = makeTx('a');
        auto const second = makeTx('b');
        std::vector<std::uint8_t> wire = first;
        wire.insert(wire.end(), second.begin(), second.end());

        // Each message is parsed from its own bytes, whether the sequence is one buffer or is
        // cut inside the first payload and inside the second header.
        auto const runLocalTest = [&](std::vector<std::size_t> const& cuts) {
            std::vector<boost::asio::const_buffer> seq;
            std::size_t from = 0;
            for (auto const cut : cuts)
            {
                seq.emplace_back(wire.data() + from, cut - from);
                from = cut;
            }
            seq.emplace_back(wire.data() + from, wire.size() - from);

            auto handler = TestHandler{};
            auto const [bytes, ec] = invokeProtocolMessage(seq, handler);
            BEAST_EXPECT(!ec);
            BEAST_EXPECT(bytes == first.size());
            BEAST_EXPECT(handler.messageCount == 1);
            BEAST_EXPECT(handler.lastRawTransaction == std::string(200, 'a'));

            auto const rest = std::array<boost::asio::const_buffer, 1>{
                boost::asio::buffer(wire.data() + first.size(), second.size())};
            auto const [restBytes, restEc] = invokeProtocolMessage(rest, handler);
            BEAST_EXPECT(!restEc);
            BEAST_EXPECT(restBytes == second.size());
            BEAST_EXPECT(handler.messageCount == 2);
            BEAST_EXPECT(handler.lastRawTransaction == std::string(200, 'b'));
        };
        runLocalTest({});
        runLocalTest({first.size() / 2, first.size() + 3});
    }

    void
    run() override
    {
        testOversizedPingRejected();
        testOversizedPingRejectedFromHeaderAlone();
        testTxBatchDispatched();
        testBatchAckDispatched();
        testGetTxBatchesDispatched();
        testGetTxBatchesOverDigestLimitRejected();
        testNormalPingDispatched();
        testPingWithSmallUnknownFieldDispatched();
        testBackToBackMessages();
    }
};

BEAST_DEFINE_TESTSUITE(ProtocolMessage, overlay, xrpl);

}  // namespace xrpl::test
