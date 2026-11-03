#pragma once

#include <test/jtx/Env.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Peer.h>
#include <xrpld/overlay/detail/OverlayImpl.h>
#include <xrpld/overlay/detail/PeerImp.h>
#include <xrpld/overlay/detail/ProtocolVersion.h>

#include <xrpl/basics/contract.h>
#include <xrpl/basics/make_SSLContext.h>
#include <xrpl/beast/net/IPEndpoint.h>
#include <xrpl/peerfinder/Slot.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/resource/Charge.h>
#include <xrpl/resource/Consumer.h>
#include <xrpl/server/Handoff.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>

#include <xrpl.pb.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * A real `PeerImp` that captures the messages it would have sent.
 *
 * Only `send` and `run` are overridden, so `onMessage` runs production code.
 * Derive from this to reach a `protected` `PeerImp` member.
 */
class CapturePeer : public PeerImp
{
public:
    using MiddleType = boost::beast::tcp_stream;
    using StreamType = boost::beast::ssl_stream<MiddleType>;
    using SocketType = boost::asio::ip::tcp::socket;

    /**
     * Takes `PeerImp`'s two rvalue-reference parameters by value instead, so a
     * derived double can inherit this constructor without a never-moved-from
     * warning.
     *
     * @param app      The application owning the peer.
     * @param id       The connection id, unique among the overlay's peers.
     * @param slot     The peer finder slot; must be seated.
     * @param request  The handshake request.
     * @param publicKey  The peer's node public key.
     * @param protocol   The negotiated protocol version.
     * @param consumer   The resource manager endpoint for the peer.
     * @param streamPtr  The connection's ssl stream.
     * @param overlay    The overlay to register with.
     */
    CapturePeer(
        Application& app,
        Peer::ID id,
        std::shared_ptr<peer_finder::Slot> const& slot,
        HttpRequestType request,
        PublicKey const& publicKey,
        ProtocolVersion protocol,
        resource::Consumer consumer,
        std::unique_ptr<StreamType> streamPtr,
        OverlayImpl& overlay)
        : PeerImp(
              app,
              id,
              slot,
              std::move(request),
              publicKey,
              protocol,
              consumer,  // copy-only, so `std::move` would be a copy anyway
              std::move(streamPtr),
              overlay)
    {
    }

    ~CapturePeer() override = default;

    /**
     * Does nothing, so the peer stays registered. The real `run()` reaches
     * `PeerImp::doAccept`, which fails on an unconnected socket and detaches.
     */
    void
    run() override
    {
    }

    /**
     * Captures the message instead of writing it, so replies are observable.
     */
    void
    send(std::shared_ptr<Message> const& m) override
    {
        sent_.push_back(m);
    }

    /**
     * @return Every message sent to this peer, in order.
     */
    std::vector<std::shared_ptr<Message>> const&
    sent() const
    {
        return sent_;
    }

    /**
     * @return Every transaction carried by a sent mtTRANSACTION or mtTRANSACTIONS message, in
     *         order.
     */
    std::vector<protocol::TMTransaction>
    sentTransactions() const
    {
        // Message header: 4 bytes of size and flags, then 2 bytes of message type.
        constexpr std::size_t kHeaderBytes = 6;
        std::vector<protocol::TMTransaction> out;
        for (auto const& m : sent_)
        {
            auto const& buffer = m->getBuffer(compression::Compressed::Off);
            if (buffer.size() <= kHeaderBytes)
                continue;
            auto const type = (buffer[4] << 8) | buffer[5];
            auto const* const body = buffer.data() + kHeaderBytes;
            auto const size = static_cast<int>(buffer.size() - kHeaderBytes);
            if (type == protocol::mtTRANSACTION)
            {
                protocol::TMTransaction tx;
                if (tx.ParseFromArray(body, size))
                    out.push_back(std::move(tx));
            }
            else if (type == protocol::mtTRANSACTIONS)
            {
                protocol::TMTransactions txs;
                if (txs.ParseFromArray(body, size))
                    out.insert(out.end(), txs.transactions().begin(), txs.transactions().end());
            }
        }
        return out;
    }

    /**
     * Delivers `m` as `invokeProtocolMessage` does, so the receive charge `onMessageEnd` takes
     * applies as it does on the wire.
     *
     * @param type  The message type the header would carry.
     * @param m     The message.
     */
    template <class M>
    void
    receive(protocol::MessageType type, std::shared_ptr<M> const& m)
    {
        auto const size = m->ByteSizeLong();
        onMessageBegin(type, m, size, size, false);
        onMessage(m);
        onMessageEnd(type, m);
    }

    /**
     * @return The most recent message sent, or null if there was none.
     */
    std::shared_ptr<Message>
    lastSent() const
    {
        return sent_.empty() ? nullptr : sent_.back();
    }

    /**
     * Reads the accumulated charge without draining it through `charge()`.
     *
     * @return The charge accumulated on the peer so far.
     */
    resource::Charge
    feeCharge() const
    {
        return currentFeeCharge();
    }

    /**
     * Records each charge applied off the I/O path, then applies it.
     */
    void
    charge(resource::Charge const& fee, std::string const& context) override
    {
        {
            std::scoped_lock const lock(chargesMutex_);
            charges_.push_back(fee);
        }
        PeerImp::charge(fee, context);
    }

    /**
     * @return Every charge passed to `charge()`, in order.
     */
    std::vector<resource::Charge>
    charges() const
    {
        std::scoped_lock const lock(chargesMutex_);
        return charges_;
    }

private:
    std::vector<std::shared_ptr<Message>> sent_;
    mutable std::mutex chargesMutex_;
    std::vector<resource::Charge> charges_;
};

/**
 * A `CapturePeer` that also records the thread each send runs on.
 */
class ThreadPeer : public CapturePeer
{
public:
    using CapturePeer::CapturePeer;

    void
    send(std::shared_ptr<Message> const& m) override
    {
        threads_.push_back(std::this_thread::get_id());
        CapturePeer::send(m);
    }

    /**
     * @return The thread of every send, in order.
     */
    std::vector<std::thread::id> const&
    threads() const
    {
        return threads_;
    }

private:
    std::vector<std::thread::id> threads_;
};

namespace detail {

// `inline` so the functions below name one entity across translation units.
inline constexpr std::uint16_t kCapturePeerPort = 51235;

/**
 * Non-template, so all `makeCapturePeer` instantiations share one counter. A
 * per-instantiation counter would give two peer types the same id, and
 * `addActive` would silently drop the second from `ids_`.
 *
 * @return The next unused connection id.
 */
inline Peer::ID
nextCapturePeerId()
{
    static Peer::ID id{0};
    return ++id;
}

/**
 * Non-template for the same reason as `nextCapturePeerId`. Each peer needs its
 * own address, not just its own port: the peer finder caps inbound connections
 * per address at `ipLimit`, which is at most 2 unless configured.
 *
 * @return The next unused remote endpoint.
 */
inline beast::ip::Endpoint
nextCapturePeerRemote()
{
    // From 172.2.0.1 upward, so ~900k fit before reaching 172.16/12, where the
    // peer finder would treat them as private rather than as real inbound.
    static std::uint32_t next{0xAC020001};
    return beast::ip::Endpoint(boost::asio::ip::address_v4(next++), kCapturePeerPort);
}

/**
 * Outlives every peer, whose stream keeps a reference to it. `PeerImp::charge`
 * posts a handler holding the peer, so a peer can outlive its caller's scope.
 *
 * @return The ssl context every test peer's stream is built on.
 */
inline boost::asio::ssl::context&
capturePeerSslContext()
{
    static std::shared_ptr<boost::asio::ssl::context> const kContext{makeSslContext("")};
    return *kContext;
}

}  // namespace detail

/**
 * Build an active test peer on a given stream and register it with the overlay.
 *
 * @tparam PeerType  The peer class to build; must derive from `PeerImp` and take
 *                   `CapturePeer`'s constructor arguments.
 * @param env        The environment owning the overlay.
 * @param streamPtr  The connection's ssl stream; its socket and executor become the peer's.
 * @param key        The peer's node public key, or unseated for a fresh random
 *                   one.
 * @param request    The handshake request. `PeerImp` reads its `X-Protocol-Ctl`
 *                   header in the constructor to negotiate features.
 * @return The peer, already registered with the overlay. Throws if the peer
 *         finder refused a slot.
 */
template <class PeerType = CapturePeer>
std::shared_ptr<PeerType>
makeCapturePeerOnStream(
    jtx::Env& env,
    std::unique_ptr<CapturePeer::StreamType> streamPtr,
    std::optional<PublicKey> key = std::nullopt,
    HttpRequestType request = {})
{
    auto& overlay = dynamic_cast<OverlayImpl&>(env.app().getOverlay());

    beast::ip::Endpoint const local(
        boost::asio::ip::make_address("172.1.1.1"), detail::kCapturePeerPort);
    auto const remote = detail::nextCapturePeerRemote();

    auto const consumer = overlay.resourceManager().newInboundEndpoint(remote);
    auto [slot, _] = overlay.peerFinder().newInboundSlot(local, remote);

    // Unseated when the endpoint is already connected or at the per-address
    // limit. `PeerImp` dereferences the slot, so fail here, not there.
    if (!slot)
    {
        Throw<std::runtime_error>("makeCapturePeer: no slot for " + to_string(remote));
    }

    if (!key)
        key = PublicKey(std::get<0>(randomKeyPair(KeyType::Ed25519)));

    auto peer = std::make_shared<PeerType>(
        env.app(),
        detail::nextCapturePeerId(),
        slot,
        std::move(request),
        *key,
        // An unsupported version fails every `supportsFeature` test, so a
        // version-gated reply would only ever take its legacy branch.
        newestSupportedProtocolVersion(),
        consumer,
        std::move(streamPtr),
        overlay);

    overlay.addActive(peer);
    return peer;
}

/**
 * Build an active `CapturePeer` on an unconnected socket and register it with the overlay.
 *
 * @tparam PeerType  The peer class to build; must derive from `CapturePeer` and
 *                   inherit its constructor.
 * @param env      The environment owning the overlay.
 * @param key      The peer's node public key, or unseated for a fresh random
 *                 one.
 * @param request  The handshake request. `PeerImp` reads its `X-Protocol-Ctl`
 *                 header in the constructor to negotiate features.
 * @param ioContext  The io_context the peer's socket and strand run on, or null for the
 *                   application's. A test that runs its own decides when the peer's charges apply.
 * @return The peer, already registered with the overlay. Throws if the peer
 *         finder refused a slot.
 */
template <class PeerType = CapturePeer>
std::shared_ptr<PeerType>
makeCapturePeer(
    jtx::Env& env,
    std::optional<PublicKey> key = std::nullopt,
    HttpRequestType request = {},
    boost::asio::io_context* ioContext = nullptr)
{
    auto streamPtr = std::make_unique<CapturePeer::StreamType>(
        CapturePeer::SocketType(ioContext != nullptr ? *ioContext : env.app().getIOContext()),
        detail::capturePeerSslContext());
    return makeCapturePeerOnStream<PeerType>(
        env, std::move(streamPtr), std::move(key), std::move(request));
}

}  // namespace xrpl::test
