#include <xrpld/overlay/detail/SendBatch.h>

#include <xrpld/overlay/Compression.h>
#include <xrpld/overlay/Message.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <memory>

namespace xrpl {

SendBatch
gatherSendBuffers(
    std::deque<std::shared_ptr<Message>> const& queue,
    std::size_t maxMessages,
    std::size_t maxBytes,
    compression::Compressed compressed)
{
    SendBatch batch;
    auto const limit = std::min(maxMessages, queue.size());
    batch.buffers.reserve(limit);

    std::size_t bytes = 0;
    for (std::size_t i = 0; i < limit; ++i)
    {
        auto const& buffer = queue[i]->getBuffer(compressed);
        // The first message goes whatever its size, so a large one still leaves the queue.
        if (i != 0 && bytes + buffer.size() > maxBytes)
            break;
        bytes += buffer.size();
        batch.buffers.emplace_back(buffer.data(), buffer.size());
    }

    batch.count = batch.buffers.size();
    return batch;
}

}  // namespace xrpl
