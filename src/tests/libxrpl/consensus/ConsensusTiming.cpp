#include <xrpl/consensus/Consensus.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/consensus/ConsensusTypes.h>

#include <csf/Peer.h>
#include <csf/PeerGroup.h>
#include <csf/Sim.h>
#include <csf/SimTime.h>
#include <csf/Tx.h>
#include <gtest/gtest.h>
#include <helpers/TestSink.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string>

namespace xrpl::test {

namespace {

// Splits a "consensus k=v k=v ..." Perf line into its fields.
std::map<std::string, std::string>
parseConsensusLine(std::string const& line)
{
    std::map<std::string, std::string> fields;
    std::istringstream in(line);
    std::string word;
    in >> word;
    if (word != "consensus")
        return fields;
    while (in >> word)
    {
        auto const eq = word.find('=');
        if (eq != std::string::npos)
            fields[word.substr(0, eq)] = word.substr(eq + 1);
    }
    return fields;
}

std::int64_t
asInt(std::map<std::string, std::string> const& fields, std::string const& key)
{
    auto const it = fields.find(key);
    if (it == fields.end())
        return -1;
    return std::stoll(it->second);
}

}  // namespace

TEST(ConsensusTimingTest, close_reasons)
{
    using namespace std::chrono_literals;
    ConsensusParms const p{};
    beast::Journal const j{TestSink::instance()};
    auto const close = [&](bool anyTx,
                           std::size_t prevProposers,
                           std::size_t closed,
                           std::size_t validated,
                           std::chrono::milliseconds prevRound,
                           std::chrono::milliseconds sinceClose,
                           std::chrono::milliseconds open) {
        return shouldCloseLedger(
            anyTx, prevProposers, closed, validated, prevRound, sinceClose, open, 15s, p, j);
    };

    EXPECT_EQ(close(true, 10, 0, 0, -10s, 10s, 1s), ConsensusOpenEnd::Unexpected);
    EXPECT_EQ(close(true, 10, 3, 3, 3s, 3s, 1s), ConsensusOpenEnd::PeersClosedOrValidated);
    EXPECT_EQ(close(false, 10, 0, 0, 3s, 15s, 1s), ConsensusOpenEnd::Idle);
    EXPECT_EQ(close(false, 10, 0, 0, 3s, 14s, 14s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 3s, 3s, 1s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 3s, 3s, 2s), ConsensusOpenEnd::MinClose);
    EXPECT_EQ(close(true, 10, 0, 0, 6s, 6s, 2s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 6s, 6s, 3s), ConsensusOpenEnd::PrevRound);
}

TEST(ConsensusTimingTest, perf_line_fields)
{
    using namespace csf;
    using namespace std::chrono;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(5);
    peers.trustAndConnect(peers, round<milliseconds>(0.2 * parms.ledgerGRANULARITY));

    for (Peer* p : peers)
        p->submit(Tx(static_cast<std::uint32_t>(p->id)));
    sim.run(1);
    for (Peer* p : peers)
        p->submit(Tx(100 + static_cast<std::uint32_t>(p->id)));
    sim.run(1);

    ASSERT_TRUE(sim.synchronized());

    std::set<std::string> const openEnds{
        "unexpected", "minclose", "prevround", "peers_closed_or_validated", "idle"};
    std::set<std::string> const establishEnds{
        "consensus",
        "minconsensus_floor",
        "threequarter_rule",
        "maxconsensus",
        "stalled",
        "expired",
        "moved_on"};
    std::set<std::string> const avalancheLevels{"init", "mid", "late", "stuck"};

    for (Peer const* p : peers)
    {
        ASSERT_EQ(p->consensusLines.size(), 2u);
        for (std::size_t i = 0; i < p->consensusLines.size(); ++i)
        {
            auto const fields = parseConsensusLine(p->consensusLines[i]);
            SCOPED_TRACE(p->consensusLines[i]);
            for (auto const* key :
                 {"seq",
                  "open_ms",
                  "establish_ms",
                  "ticks_in_establish",
                  "position_updates",
                  "peer_positions_at_accept",
                  "proposers_prev",
                  "converge_pct",
                  "avalanche",
                  "avalanche_pct",
                  "close_time",
                  "disputes",
                  "open_ended_by",
                  "establish_ended_by"})
            {
                EXPECT_TRUE(fields.contains(key)) << key;
            }
            EXPECT_EQ(asInt(fields, "seq"), static_cast<std::int64_t>(i + 1));
            EXPECT_GE(asInt(fields, "open_ms"), 0);
            EXPECT_GE(asInt(fields, "establish_ms"), 0);
            EXPECT_GE(asInt(fields, "ticks_in_establish"), 1);
            EXPECT_EQ(asInt(fields, "peer_positions_at_accept"), 4);
            EXPECT_EQ(asInt(fields, "position_updates"), 0);
            EXPECT_EQ(asInt(fields, "disputes"), 0);
            EXPECT_TRUE(openEnds.contains(fields.at("open_ended_by")));
            EXPECT_TRUE(establishEnds.contains(fields.at("establish_ended_by")));
            EXPECT_TRUE(avalancheLevels.contains(fields.at("avalanche")));
            EXPECT_EQ(fields.at("close_time"), "agree");
        }

        auto const first = parseConsensusLine(p->consensusLines[0]);
        auto const second = parseConsensusLine(p->consensusLines[1]);
        // The genesis ledger's close time is far in the past, so the first
        // round closes on its first check.
        EXPECT_EQ(first.at("open_ended_by"), "unexpected");
        EXPECT_EQ(asInt(first, "proposers_prev"), 0);
        EXPECT_EQ(asInt(second, "proposers_prev"), 4);
        // All peers agree on the first check after close, so the wait for
        // the consensus floor is what ends establish.
        EXPECT_EQ(second.at("establish_ended_by"), "minconsensus_floor");
        EXPECT_EQ(second.at("avalanche"), "init");
        EXPECT_EQ(asInt(second, "avalanche_pct"), 50);
    }
}

}  // namespace xrpl::test
