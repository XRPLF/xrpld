#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/overlay/detail/ProtocolVersion.h>
#include <xrpld/overlay/detail/SendBatch.h>
#include <xrpld/overlay/detail/Tuning.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/peerfinder/Slot.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/resource/Consumer.h>
#include <xrpl/server/Handoff.h>

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream_base.hpp>
#include <boost/system/error_code.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

// A real `PeerImp` that writes its sends to the socket and never reads, so a test owns the far end.
class WirePeer : public PeerImp
{
public:
    // Takes `PeerImp`'s rvalue-reference parameters by value, as `CapturePeer` does.
    WirePeer(
        Application& app,
        Peer::ID id,
        std::shared_ptr<peer_finder::Slot> const& slot,
        HttpRequestType request,
        PublicKey const& publicKey,
        ProtocolVersion protocol,
        resource::Consumer consumer,
        std::unique_ptr<CapturePeer::StreamType> streamPtr,
        OverlayImpl& overlay)
        : PeerImp(
              app,
              id,
              slot,
              std::move(request),
              publicKey,
              protocol,
              consumer,
              std::move(streamPtr),
              overlay)
    {
    }

    // Does nothing, so no handshake or read starts on the connected socket.
    void
    run() override
    {
    }
};

}  // namespace

class WriteBatch_test : public beast::unit_test::Suite
{
    using Queue = std::deque<std::shared_ptr<Message>>;
    static constexpr auto kOff = compression::Compressed::Off;
    static constexpr std::size_t kKiB = 1024;
    static constexpr std::size_t kIndexBytes = 4;

    // A TMTransaction message `bytes` long once packed, its raw transaction led by `index`.
    static std::shared_ptr<Message>
    makeMessage(std::size_t bytes, std::uint32_t index)
    {
        std::string raw(bytes, '\0');
        for (std::size_t i = 0; i < kIndexBytes; ++i)
            raw[i] = static_cast<char>((index >> (8 * (kIndexBytes - 1 - i))) & 0xFF);

        protocol::TMTransaction tx;
        tx.set_status(protocol::tsNEW);
        tx.set_rawtransaction(raw);
        while (Message::totalSize(tx) > bytes)
        {
            raw.pop_back();
            tx.set_rawtransaction(raw);
        }
        return std::make_shared<Message>(tx, protocol::mtTRANSACTION);
    }

    static Queue
    makeQueue(std::size_t count, std::size_t bytes)
    {
        Queue queue;
        for (std::size_t i = 0; i < count; ++i)
            queue.push_back(makeMessage(bytes, static_cast<std::uint32_t>(i)));
        return queue;
    }

    // True when `batch` holds the first `count` messages of `queue`, in order.
    static bool
    holdsFront(SendBatch const& batch, Queue const& queue, std::size_t count)
    {
        if (batch.count != count || batch.buffers.size() != count)
            return false;
        for (std::size_t i = 0; i < count; ++i)
        {
            auto const& expected = queue[i]->getBuffer(kOff);
            if (batch.buffers[i].data() != expected.data() ||
                batch.buffers[i].size() != expected.size())
                return false;
        }
        return true;
    }

    void
    testGatherCount()
    {
        testcase("gather: message cap");

        auto const queue = makeQueue(100, 300);
        BEAST_EXPECT(queue.front()->getBuffer(kOff).size() == 300);

        BEAST_EXPECT(
            holdsFront(gatherSendBuffers(queue, 64, tuning::kWriteBatchMaxBytes, kOff), queue, 64));
        BEAST_EXPECT(
            holdsFront(gatherSendBuffers(queue, 1, tuning::kWriteBatchMaxBytes, kOff), queue, 1));

        auto const few = makeQueue(10, 300);
        BEAST_EXPECT(
            holdsFront(gatherSendBuffers(few, 64, tuning::kWriteBatchMaxBytes, kOff), few, 10));
    }

    void
    testGatherBytes()
    {
        testcase("gather: byte cap");

        // A first message larger than the byte cap is written alone.
        auto big = makeQueue(3, 300);
        big.push_front(makeMessage(300 * kKiB, 0));
        BEAST_EXPECT(big.front()->getBuffer(kOff).size() > tuning::kWriteBatchMaxBytes);
        BEAST_EXPECT(
            holdsFront(gatherSendBuffers(big, 64, tuning::kWriteBatchMaxBytes, kOff), big, 1));

        // The cap stops before the message that would pass it; one that reaches it exactly fits.
        auto const four = makeQueue(4, 300);
        BEAST_EXPECT(holdsFront(gatherSendBuffers(four, 64, 900, kOff), four, 3));
        BEAST_EXPECT(holdsFront(gatherSendBuffers(four, 64, 899, kOff), four, 2));

        auto const wide = makeQueue(256, 2 * kKiB);
        BEAST_EXPECT(holdsFront(
            gatherSendBuffers(wide, 256, tuning::kWriteBatchMaxBytes, kOff),
            wide,
            tuning::kWriteBatchMaxBytes / (2 * kKiB)));
    }

    void
    testDelivery(std::size_t writeBatch)
    {
        testcase("delivery: in order with write_batch " + std::to_string(writeBatch));
        using namespace jtx;

        constexpr std::uint32_t kMessages = 200;
        constexpr std::size_t kBytes = 300;

        Env env{*this, envconfig([writeBatch](std::unique_ptr<Config> cfg) {
                    cfg->overlayWriteBatch = writeBatch;
                    return cfg;
                })};

        boost::asio::io_context senderContext;
        boost::asio::io_context receiverContext;
        auto& sslContext = detail::capturePeerSslContext();

        boost::asio::ip::tcp::acceptor acceptor(
            receiverContext, {boost::asio::ip::address_v4::loopback(), 0});
        auto senderStream = std::make_unique<CapturePeer::StreamType>(
            CapturePeer::SocketType(senderContext), sslContext);
        CapturePeer::StreamType receiver(CapturePeer::SocketType(receiverContext), sslContext);
        senderStream->next_layer().socket().connect(acceptor.local_endpoint());
        acceptor.accept(receiver.next_layer().socket());

        // Both ends finish the TLS handshake before the peer takes the sender's stream.
        boost::system::error_code serverEc;
        boost::system::error_code clientEc;
        std::thread serverHandshake(
            [&] { receiver.handshake(boost::asio::ssl::stream_base::server, serverEc); });
        senderStream->handshake(boost::asio::ssl::stream_base::client, clientEc);
        serverHandshake.join();
        if (!BEAST_EXPECT(!serverEc && !clientEc))
            return;

        auto const peer = makeCapturePeerOnStream<WirePeer>(env, std::move(senderStream));

        // Every send waits on the peer's strand until the sender's context runs, so each write
        // after the first finds many messages queued.
        for (std::uint32_t i = 0; i < kMessages; ++i)
            peer->send(makeMessage(kBytes, i));
        std::thread sender([&] { senderContext.run(); });

        std::vector<std::uint8_t> received;
        std::vector<std::uint8_t> chunk(64 * kKiB);
        std::size_t largestRead = 0;
        std::function<void(boost::system::error_code const&, std::size_t)> onRead;
        onRead = [&](boost::system::error_code const& ec, std::size_t n) {
            if (ec)
                return;
            largestRead = std::max(largestRead, n);
            received.insert(
                received.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
            if (received.size() < kMessages * kBytes)
                receiver.async_read_some(boost::asio::buffer(chunk), onRead);
        };
        receiver.async_read_some(boost::asio::buffer(chunk), onRead);
        receiverContext.run_for(std::chrono::seconds{30});
        sender.join();

        std::vector<std::uint32_t> indexes;
        std::size_t offset = 0;
        while (offset + compression::kHeaderBytes <= received.size())
        {
            auto const* const header = received.data() + offset;
            std::size_t const size = (std::size_t{header[0]} << 24) |
                (std::size_t{header[1]} << 16) | (std::size_t{header[2]} << 8) | header[3];
            auto const type = (header[4] << 8) | header[5];
            if (type != protocol::mtTRANSACTION ||
                offset + compression::kHeaderBytes + size > received.size())
                break;

            protocol::TMTransaction tx;
            if (!tx.ParseFromArray(header + compression::kHeaderBytes, static_cast<int>(size)) ||
                tx.rawtransaction().size() < kIndexBytes)
                break;
            std::uint32_t index = 0;
            for (std::size_t i = 0; i < kIndexBytes; ++i)
                index = (index << 8) | static_cast<std::uint8_t>(tx.rawtransaction()[i]);
            indexes.push_back(index);
            offset += compression::kHeaderBytes + size;
        }

        std::vector<std::uint32_t> expected(kMessages);
        std::ranges::iota(expected, 0u);
        BEAST_EXPECT(offset == received.size());
        BEAST_EXPECT(indexes == expected);

        // A read longer than one message comes from one TLS record, so one write, of several.
        BEAST_EXPECT((largestRead > kBytes) == (writeBatch > 1));
    }

public:
    void
    run() override
    {
        testGatherCount();
        testGatherBytes();
        testDelivery(1);
        testDelivery(64);
    }
};

BEAST_DEFINE_TESTSUITE(WriteBatch, overlay, xrpl);

}  // namespace xrpl::test
