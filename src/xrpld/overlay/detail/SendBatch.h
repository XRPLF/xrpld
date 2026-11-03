#pragma once

#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>

#include <boost/asio/buffer.hpp>

#include <cstddef>
#include <deque>
#include <memory>
#include <vector>

namespace xrpl {

/**
 * The messages at the front of a peer's send queue, gathered for one write.
 */
struct SendBatch
{
    /**
     * One buffer per message, in queue order.
     */
    std::vector<boost::asio::const_buffer> buffers;

    /**
     * How many messages from the front of the queue `buffers` holds.
     */
    std::size_t count = 0;
};

/**
 * Gather the packed buffers of messages from the front of a send queue.
 *
 * The buffers point into the messages, so they stay valid while the messages
 * stay in the queue.
 *
 * @param queue        The send queue, oldest message first.
 * @param maxMessages  The most messages to gather.
 * @param maxBytes     The most bytes to gather, except that the first message
 *                     is gathered whatever its size.
 * @param compressed   Whether to take each message's compressed buffer, as
 *                     `Message::getBuffer` does.
 * @return The buffers of the gathered messages and their count; empty only
 *         when `queue` is empty or `maxMessages` is 0.
 */
SendBatch
gatherSendBuffers(
    std::deque<std::shared_ptr<Message>> const& queue,
    std::size_t maxMessages,
    std::size_t maxBytes,
    compression::Compressed compressed);

}  // namespace xrpl
