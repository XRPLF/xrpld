#pragma once

#include <xrpl/basics/SHAMapHash.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/shamap/SHAMap.h>
#include <xrpl/shamap/SHAMapTreeNode.h>

#include <cstddef>
#include <utility>

namespace xrpl::tests {

/**
 * @brief Write the nodes of a map to a node store, except one.
 *
 * A map that is then loaded from the store by its root hash misses that one
 * node, so a walk that reads it throws SHAMapMissingNode. The store has no
 * removal, so the node is left out at the write.
 *
 * Depends only on libxrpl, so either test tree can include it.
 *
 * @param source The map to write. It holds all its nodes, and each node has
 *        its hash, which SHAMap::getHash() makes sure of.
 * @param db The node store to write to. It does not hold the node to leave
 *        out.
 * @param leftOut The hash of the node to leave out.
 * @return How many nodes the store received.
 */
[[nodiscard]] inline std::size_t
storeNodesExcept(SHAMap const& source, node_store::Database& db, SHAMapHash const& leftOut)
{
    auto stored = 0uz;
    source.visitNodes([&](SHAMapTreeNode& node) {
        if (node.getHash() != leftOut)
        {
            Serializer s;
            node.serializeWithPrefix(s);
            // The ledger sequence is only a hint for the store, so the test gives none.
            db.store(
                NodeObjectType::AccountNode, std::move(s.modData()), node.getHash().asUInt256(), 0);
            ++stored;
        }
        return true;
    });
    return stored;
}

}  // namespace xrpl::tests
