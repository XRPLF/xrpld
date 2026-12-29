#include <test/jtx/Env.h>
#include <test/jtx/envconfig.h>
#include <test/overlay/CapturePeer.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/core/Config.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/detail/Handshake.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/overlay/detail/ProtocolMessage.h>
#include <xrpld/overlay/detail/ProtocolVersion.h>
#include <xrpld/overlay/detail/SendBatch.h>
#include <xrpld/overlay/detail/Tuning.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/peerfinder/Slot.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/resource/Consumer.h>
#include <xrpl/server/Handoff.h>

#include <boost/asio/buffer.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream_base.hpp>
#include <boost/beast/core/multi_buffer.hpp>
#include <boost/system/error_code.hpp>

#include <xrpl.pb.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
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

    static std::string
    encodeIndex(std::uint32_t index, std::size_t bytes)
    {
        std::string out(std::max(bytes, kIndexBytes), '\0');
        for (std::size_t i = 0; i < kIndexBytes; ++i)
            out[i] = static_cast<char>((index >> (8 * (kIndexBytes - 1 - i))) & 0xFF);
        return out;
    }

    static std::uint32_t
    decodeIndex(std::string const& bytes)
    {
        std::uint32_t index = 0;
        for (std::size_t i = 0; i < kIndexBytes && i < bytes.size(); ++i)
            index = (index << 8) | static_cast<std::uint8_t>(bytes[i]);
        return index;
    }

    // A TMLedgerData message carrying one node of `bytes` bytes, its sequence `index`.
    static std::shared_ptr<Message>
    makeLedgerData(std::uint32_t index, std::size_t bytes)
    {
        protocol::TMLedgerData data;
        data.set_ledgerhash(std::string(32, 'h'));
        data.set_ledgerseq(index);
        data.set_type(protocol::liAS_NODE);
        data.add_nodes()->set_nodedata(std::string(bytes, static_cast<char>('a' + (index % 26))));
        return std::make_shared<Message>(data, protocol::mtLEDGER_DATA);
    }

    // A TMProposeSet message, its sequence `index`.
    static std::shared_ptr<Message>
    makeProposal(std::uint32_t index)
    {
        protocol::TMProposeSet propose;
        propose.set_proposeseq(index);
        propose.set_currenttxhash(std::string(32, 'c'));
        propose.set_nodepubkey(std::string(33, 'k'));
        propose.set_closetime(index);
        propose.set_signature(std::string(72, 's'));
        propose.set_previousledger(std::string(32, 'p'));
        return std::make_shared<Message>(propose, protocol::mtPROPOSE_LEDGER);
    }

    // A TMValidation message whose serialized validation is led by `index`.
    static std::shared_ptr<Message>
    makeValidation(std::uint32_t index)
    {
        protocol::TMValidation validation;
        validation.set_validation(encodeIndex(index, 300));
        return std::make_shared<Message>(validation, protocol::mtVALIDATION);
    }

    // A TMGetLedger message for a transaction set, its sequence `index`.
    static std::shared_ptr<Message>
    makeGetLedger(std::uint32_t index)
    {
        protocol::TMGetLedger get;
        get.set_itype(protocol::liTS_CANDIDATE);
        get.set_ledgerhash(std::string(32, 'g'));
        get.set_ledgerseq(index);
        get.add_nodeids(std::string(33, '\0'));
        return std::make_shared<Message>(get, protocol::mtGET_LEDGER);
    }

    // Message `index` of a delivery: all 300-byte transactions, or a cycle of types and sizes
    // up to 70 KiB.
    static std::shared_ptr<Message>
    makeDeliveryMessage(std::uint32_t index, bool mixed)
    {
        if (!mixed)
            return makeMessage(300, index);
        switch (index % 5)
        {
            case 0:
                return makeMessage(300, index);
            case 1:
                return makeLedgerData(index, 20 * kKiB);
            case 2:
                return makeProposal(index);
            case 3:
                return makeValidation(index);
            default:
                return makeLedgerData(index, 70 * kKiB);
        }
    }

    // Records the index each received message carries, as `PeerImp` would receive it.
    struct IndexReceiver
    {
        bool compression = false;
        std::vector<std::uint32_t> indexes;
        std::size_t unexpected = 0;

        [[nodiscard]] bool
        compressionEnabled() const
        {
            return compression;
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

        void
        onMessageUnknown(std::uint16_t, std::size_t)
        {
            ++unexpected;
        }

        void
        onMessageRejected(std::uint16_t, RejectedSize const&, MessageRejection)
        {
            ++unexpected;
        }

        void
        onMessageBegin(
            std::uint16_t,
            std::shared_ptr<::google::protobuf::Message> const&,
            std::size_t,
            std::size_t,
            bool)
        {
        }

        void
        onMessageEnd(std::uint16_t, std::shared_ptr<::google::protobuf::Message> const&)
        {
        }

        template <class T>
        void
        onMessage(std::shared_ptr<T> const&)
        {
            ++unexpected;
        }

        void
        onMessage(std::shared_ptr<protocol::TMTransaction> const& m)
        {
            indexes.push_back(decodeIndex(m->rawtransaction()));
        }

        void
        onMessage(std::shared_ptr<protocol::TMLedgerData> const& m)
        {
            indexes.push_back(m->ledgerseq());
        }

        void
        onMessage(std::shared_ptr<protocol::TMProposeSet> const& m)
        {
            indexes.push_back(m->proposeseq());
        }

        void
        onMessage(std::shared_ptr<protocol::TMValidation> const& m)
        {
            indexes.push_back(decodeIndex(m->validation()));
        }

        void
        onMessage(std::shared_ptr<protocol::TMGetLedger> const& m)
        {
            indexes.push_back(m->ledgerseq());
        }
    };

    // A `WirePeer` sending over loopback TLS to `receiver`, whose context the test runs.
    std::shared_ptr<WirePeer>
    connectWirePeer(
        jtx::Env& env,
        boost::asio::io_context& senderContext,
        boost::asio::io_context& receiverContext,
        CapturePeer::StreamType& receiver,
        bool compression)
    {
        boost::asio::ip::tcp::acceptor acceptor(
            receiverContext, {boost::asio::ip::address_v4::loopback(), 0});
        auto senderStream = std::make_unique<CapturePeer::StreamType>(
            CapturePeer::SocketType(senderContext), detail::capturePeerSslContext());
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
            return nullptr;

        HttpRequestType request;
        request.insert(
            "X-Protocol-Ctl", makeFeaturesRequestHeader(compression, false, false, false));
        auto peer = makeCapturePeerOnStream<WirePeer>(
            env, std::move(senderStream), std::nullopt, std::move(request));
        BEAST_EXPECT(peer->compressionEnabled() == compression);
        return peer;
    }

    struct Received
    {
        boost::system::error_code parseEc;
        std::size_t largestRead = 0;
    };

    // Reads and parses as `PeerImp::onReadMessage` does until `handler` holds `count` messages.
    static Received
    receive(
        CapturePeer::StreamType& receiver,
        boost::asio::io_context& receiverContext,
        IndexReceiver& handler,
        std::size_t count)
    {
        Received received;
        boost::beast::multi_buffer readBuffer;
        std::function<void(boost::system::error_code const&, std::size_t)> onRead;
        onRead = [&](boost::system::error_code const& ec, std::size_t n) {
            if (ec)
                return;
            received.largestRead = std::max(received.largestRead, n);
            readBuffer.commit(n);
            while (readBuffer.size() > 0)
            {
                auto const [consumed, invokeEc] = invokeProtocolMessage(readBuffer.data(), handler);
                if (invokeEc)
                {
                    received.parseEc = invokeEc;
                    return;
                }
                if (consumed == 0)
                    break;
                readBuffer.consume(consumed);
            }
            if (handler.indexes.size() < count)
            {
                receiver.async_read_some(readBuffer.prepare(tuning::kReadBufferBytes), onRead);
            }
        };
        receiver.async_read_some(readBuffer.prepare(tuning::kReadBufferBytes), onRead);
        receiverContext.run_for(std::chrono::seconds{30});
        return received;
    }

    struct Delivery
    {
        std::size_t writeBatch = 1;
        bool compression = false;
        bool mixed = false;
        std::size_t threads = 1;
        bool sendPriority = false;
    };

    void
    testDelivery(Delivery const& d)
    {
        testcase(
            "delivery: write_batch " + std::to_string(d.writeBatch) + ", compression " +
            (d.compression ? "on" : "off") + ", " + (d.mixed ? "mixed" : "300-byte") +
            " messages, " + std::to_string(d.threads) + " sending thread(s), send_priority " +
            (d.sendPriority ? "1" : "0"));
        using namespace jtx;

        constexpr std::uint32_t kMessages = 200;

        Env env{*this, envconfig([&d](std::unique_ptr<Config> cfg) {
                    cfg->overlayWriteBatch = d.writeBatch;
                    cfg->overlaySendPriority = d.sendPriority;
                    cfg->compression = d.compression;
                    return cfg;
                })};

        boost::asio::io_context senderContext;
        boost::asio::io_context receiverContext;
        CapturePeer::StreamType receiver(
            CapturePeer::SocketType(receiverContext), detail::capturePeerSslContext());
        auto const peer =
            connectWirePeer(env, senderContext, receiverContext, receiver, d.compression);
        if (!peer)
            return;

        auto const mode = d.compression ? compression::Compressed::On : kOff;
        std::vector<std::shared_ptr<Message>> messages;
        std::size_t largestMessage = 0;
        for (std::uint32_t i = 0; i < kMessages; ++i)
        {
            messages.push_back(makeDeliveryMessage(i, d.mixed));
            largestMessage = std::max(largestMessage, messages.back()->getBuffer(mode).size());
        }

        // One thread queues every send before the sender's context runs, so each write after the
        // first finds many messages queued; several threads send while writes are in flight.
        std::thread sender;
        if (d.threads == 1)
        {
            for (auto const& m : messages)
                peer->send(m);
            sender = std::thread([&] { senderContext.run(); });
        }
        else
        {
            auto work = boost::asio::make_work_guard(senderContext);
            sender = std::thread([&] { senderContext.run(); });
            std::vector<std::thread> senders;
            senders.reserve(d.threads);
            auto const perThread = kMessages / d.threads;
            for (std::size_t t = 0; t < d.threads; ++t)
            {
                senders.emplace_back([&, t] {
                    for (auto i = t * perThread; i < (t + 1) * perThread; ++i)
                        peer->send(messages[i]);
                });
            }
            for (auto& t : senders)
                t.join();
            work.reset();
        }

        IndexReceiver handler;
        handler.compression = d.compression;
        auto const received = receive(receiver, receiverContext, handler, kMessages);

        // Closing the far end fails any write still waiting, so the sender's context stops.
        boost::system::error_code closeEc;
        receiver.next_layer().socket().close(closeEc);
        sender.join();

        BEAST_EXPECTS(!received.parseEc, received.parseEc.message());
        BEAST_EXPECT(handler.unexpected == 0);
        BEAST_EXPECT(handler.indexes.size() == kMessages);

        // Each thread's messages arrive in the order it sent them, and every message arrives;
        // with send_priority 1 that holds for its transactions and its other messages apart.
        auto const isTransaction = [&d](std::uint32_t i) { return !d.mixed || i % 5 == 0; };
        auto const perThread = kMessages / d.threads;
        for (std::size_t t = 0; t < d.threads; ++t)
        {
            for (auto const transactions : {true, false})
            {
                auto const selected = [&](std::uint32_t i) {
                    return i / perThread == t &&
                        (!d.sendPriority || isTransaction(i) == transactions);
                };
                std::vector<std::uint32_t> arrived;
                std::ranges::copy_if(handler.indexes, std::back_inserter(arrived), selected);
                std::vector<std::uint32_t> expected(kMessages);
                std::ranges::iota(expected, std::uint32_t{0});
                std::erase_if(expected, [&](std::uint32_t i) { return !selected(i); });
                BEAST_EXPECT(arrived == expected);
            }
        }

        // A read longer than any one message comes from one TLS record, so one write, of
        // several.
        if (d.threads == 1 && !d.mixed)
            BEAST_EXPECT((received.largestRead > largestMessage) == (d.writeBatch > 1));
    }

    static constexpr std::uint32_t kGetLedgerIndex = 1'000'000;
    static constexpr std::uint32_t kProposalIndex = 1'000'001;

    // The transactions in `indexes` are 0 to `count` - 1 once each in order, and the TMGetLedger
    // arrives just before the proposal; returns how many transactions arrive before it.
    std::optional<std::size_t>
    checkPriorityOrder(std::vector<std::uint32_t> const& indexes, std::uint32_t count)
    {
        std::vector<std::uint32_t> transactions;
        std::ranges::copy_if(
            indexes, std::back_inserter(transactions), [&](auto i) { return i < count; });
        std::vector<std::uint32_t> expected(count);
        std::ranges::iota(expected, std::uint32_t{0});
        BEAST_EXPECT(transactions == expected);
        BEAST_EXPECT(indexes.size() == count + 2);

        auto const getLedger = std::ranges::find(indexes, kGetLedgerIndex);
        if (!BEAST_EXPECT(getLedger != indexes.end()) ||
            !BEAST_EXPECT(
                std::next(getLedger) != indexes.end() && *std::next(getLedger) == kProposalIndex))
            return std::nullopt;
        return static_cast<std::size_t>(std::distance(indexes.begin(), getLedger));
    }

    void
    testPriorityQueued(bool sendPriority)
    {
        testcase(
            std::string("priority: TMGetLedger behind 500 queued transactions, send_priority ") +
            (sendPriority ? "1" : "0"));
        using namespace jtx;

        constexpr std::uint32_t kTransactions = 500;

        Env env{*this, envconfig([sendPriority](std::unique_ptr<Config> cfg) {
                    cfg->overlayWriteBatch = 64;
                    cfg->overlaySendPriority = sendPriority;
                    return cfg;
                })};

        boost::asio::io_context senderContext;
        boost::asio::io_context receiverContext;
        CapturePeer::StreamType receiver(
            CapturePeer::SocketType(receiverContext), detail::capturePeerSslContext());
        auto const peer = connectWirePeer(env, senderContext, receiverContext, receiver, false);
        if (!peer)
            return;

        // Every send is queued before the sender's context runs, so the first transaction is
        // written alone and the rest wait behind it.
        for (std::uint32_t i = 0; i < kTransactions; ++i)
            peer->send(makeMessage(300, i));
        peer->send(makeGetLedger(kGetLedgerIndex));
        peer->send(makeProposal(kProposalIndex));
        std::thread sender([&] { senderContext.run(); });

        IndexReceiver handler;
        auto const received = receive(receiver, receiverContext, handler, kTransactions + 2);

        boost::system::error_code closeEc;
        receiver.next_layer().socket().close(closeEc);
        sender.join();

        BEAST_EXPECTS(!received.parseEc, received.parseEc.message());
        BEAST_EXPECT(handler.unexpected == 0);
        auto const before = checkPriorityOrder(handler.indexes, kTransactions);
        BEAST_EXPECT(before == (sendPriority ? std::size_t{1} : std::size_t{kTransactions}));
    }

    void
    testPriorityStalled(bool sendPriority)
    {
        testcase(
            std::string("priority: TMGetLedger behind a stalled write, send_priority ") +
            (sendPriority ? "1" : "0"));
        using namespace jtx;

        // 16 MiB of transactions, far more than the loopback socket buffers take unread.
        constexpr std::uint32_t kTransactions = 4000;
        constexpr std::size_t kTransactionBytes = 4 * kKiB;
        constexpr std::uint32_t kQueuedBehind = 500;

        Env env{*this, envconfig([sendPriority](std::unique_ptr<Config> cfg) {
                    cfg->overlayWriteBatch = 64;
                    cfg->overlaySendPriority = sendPriority;
                    return cfg;
                })};

        boost::asio::io_context senderContext;
        boost::asio::io_context receiverContext;
        CapturePeer::StreamType receiver(
            CapturePeer::SocketType(receiverContext), detail::capturePeerSslContext());
        auto const peer = connectWirePeer(env, senderContext, receiverContext, receiver, false);
        if (!peer)
            return;

        // Writes run until the unread socket is full, leaving a batch of 64 in flight; 500 more
        // transactions and then the two control messages queue behind the rest.
        for (std::uint32_t i = 0; i < kTransactions - kQueuedBehind; ++i)
            peer->send(makeMessage(kTransactionBytes, i));
        while (senderContext.poll() != 0)
        {
        }
        for (std::uint32_t i = kTransactions - kQueuedBehind; i < kTransactions; ++i)
            peer->send(makeMessage(kTransactionBytes, i));
        peer->send(makeGetLedger(kGetLedgerIndex));
        peer->send(makeProposal(kProposalIndex));
        while (senderContext.poll() != 0)
        {
        }
        std::thread sender([&] { senderContext.run(); });

        IndexReceiver handler;
        auto const received = receive(receiver, receiverContext, handler, kTransactions + 2);

        boost::system::error_code closeEc;
        receiver.next_layer().socket().close(closeEc);
        sender.join();

        BEAST_EXPECTS(!received.parseEc, received.parseEc.message());
        BEAST_EXPECT(handler.unexpected == 0);
        auto const before = checkPriorityOrder(handler.indexes, kTransactions);
        if (!before)
            return;
        if (sendPriority)
        {
            BEAST_EXPECT(*before <= kTransactions - kQueuedBehind);
        }
        else
        {
            BEAST_EXPECT(*before == kTransactions);
        }
    }

public:
    void
    run() override
    {
        testGatherCount();
        testGatherBytes();
        testDelivery({.writeBatch = 1});
        testDelivery({.writeBatch = 64});
        testDelivery({.writeBatch = 64, .compression = true});
        testDelivery({.writeBatch = 64, .mixed = true});
        testDelivery({.writeBatch = 64, .compression = true, .mixed = true});
        testDelivery({.writeBatch = 64, .threads = 4});
        testDelivery({.writeBatch = 1, .compression = true, .mixed = true, .threads = 4});
        testDelivery({.writeBatch = 64, .compression = true, .mixed = true, .threads = 4});
        testDelivery(
            {.writeBatch = 64,
             .compression = true,
             .mixed = true,
             .threads = 4,
             .sendPriority = true});
        testPriorityQueued(false);
        testPriorityQueued(true);
        testPriorityStalled(false);
        testPriorityStalled(true);
    }
};

BEAST_DEFINE_TESTSUITE(WriteBatch, overlay, xrpl);

}  // namespace xrpl::test
