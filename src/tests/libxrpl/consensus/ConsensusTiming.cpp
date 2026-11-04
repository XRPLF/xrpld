#include <xrpl/beast/utility/Journal.h>
#include <xrpl/consensus/Consensus.h>
#include <xrpl/consensus/ConsensusCheckThrottle.h>
#include <xrpl/consensus/ConsensusParms.h>
#include <xrpl/consensus/ConsensusTypes.h>
#include <xrpl/consensus/DisputedTx.h>
#include <xrpl/json/json_value.h>

#include <csf/Peer.h>
#include <csf/PeerGroup.h>
#include <csf/Sim.h>
#include <csf/SimTime.h>
#include <csf/Tx.h>
#include <csf/Validation.h>
#include <csf/events.h>
#include <csf/ledgers.h>
#include <csf/random.h>
#include <csf/submitters.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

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

// Records when each peer accepts each ledger and which ledgers it fully validates.
struct RoundLog
{
    std::map<std::uint32_t, std::map<csf::PeerID, csf::SimTime>> acceptedAt;
    std::map<std::uint32_t, std::map<csf::PeerID, csf::Ledger::ID>> validatedId;
    std::map<csf::PeerID, std::vector<std::uint32_t>> validated;
    std::map<csf::PeerID, std::vector<csf::SimTime>> validatedAt;

    template <class E>
    void
    on(csf::PeerID, csf::SimTime, E const&)
    {
    }

    void
    on(csf::PeerID who, csf::SimTime when, csf::AcceptLedger const& e)
    {
        acceptedAt[static_cast<std::uint32_t>(e.ledger.seq())][who] = when;
    }

    void
    on(csf::PeerID who, csf::SimTime when, csf::FullyValidateLedger const& e)
    {
        auto const seq = static_cast<std::uint32_t>(e.ledger.seq());
        validatedId[seq][who] = e.ledger.id();
        validated[who].push_back(seq);
        validatedAt[who].push_back(when);
    }

    // Every peer that fully validated a sequence validated the same ledger.
    [[nodiscard]] bool
    identicalValidatedLedgers() const
    {
        return std::ranges::all_of(validatedId, [](auto const& entry) {
            auto const& byPeer = entry.second;
            return std::ranges::all_of(
                byPeer, [&byPeer](auto const& p) { return p.second == byPeer.begin()->second; });
        });
    }

    // The peer fully validated at least `atLeast` ledgers, every sequence from
    // its first to its last.
    [[nodiscard]] bool
    everyRoundValidated(csf::PeerID who, std::size_t atLeast) const
    {
        auto const it = validated.find(who);
        if (it == validated.end() || it->second.size() < atLeast)
            return false;
        for (std::size_t i = 1; i < it->second.size(); ++i)
        {
            if (it->second[i] != it->second[i - 1] + 1)
                return false;
        }
        return true;
    }

    // Largest gap between the first and last accept of a sequence that all
    // `peers` peers accepted, from sequence `from` on.
    [[nodiscard]] std::chrono::milliseconds
    maxAcceptSpread(std::size_t peers, std::uint32_t from) const
    {
        std::chrono::milliseconds spread{0};
        for (auto const& [seq, byPeer] : acceptedAt)
        {
            if (seq < from || byPeer.size() != peers)
                continue;
            auto const [lo, hi] = std::ranges::minmax_element(
                byPeer, [](auto const& a, auto const& b) { return a.second < b.second; });
            spread = std::max(
                spread,
                std::chrono::duration_cast<std::chrono::milliseconds>(hi->second - lo->second));
        }
        return spread;
    }

    // Mean time between consecutive ledgers this peer fully validated, after
    // its first `skip` validations.
    [[nodiscard]] std::chrono::milliseconds
    meanValidatedInterval(csf::PeerID who, std::size_t skip) const
    {
        auto const it = validatedAt.find(who);
        if (it == validatedAt.end() || it->second.size() < skip + 2)
            return std::chrono::milliseconds::max();
        auto const& times = it->second;
        return std::chrono::duration_cast<std::chrono::milliseconds>(times.back() - times[skip]) /
            (times.size() - skip - 1);
    }
};

// The establish phase outcomes in the Perf consensus lines of every peer.
std::multiset<std::string>
establishEnds(csf::PeerGroup const& peers)
{
    std::multiset<std::string> ends;
    for (csf::Peer const* p : peers)
    {
        for (auto const& line : p->consensusLines)
        {
            auto const fields = parseConsensusLine(line);
            if (auto const it = fields.find("establish_ended_by"); it != fields.end())
                ends.insert(it->second);
        }
    }
    return ends;
}

// Ten transactions per second, each submitted to a random peer, until `end`.
template <class Selector>
auto
submitLoad(csf::Sim& sim, Selector& selector, csf::SimTime end)
{
    using namespace std::chrono_literals;
    csf::Rate const rate{.count = 10, .duration = 1s};
    return csf::makeSubmitter(
        csf::ConstantDistribution{rate.inv()},
        sim.scheduler.now(),
        end,
        selector,
        sim.scheduler,
        sim.rng);
}

// Mean of an integer field over every peer's Perf consensus lines.
std::int64_t
meanField(csf::PeerGroup const& peers, std::string const& key)
{
    std::int64_t sum = 0;
    std::int64_t count = 0;
    for (csf::Peer const* p : peers)
    {
        for (auto const& line : p->consensusLines)
        {
            auto const value = asInt(parseConsensusLine(line), key);
            if (value >= 0)
            {
                sum += value;
                ++count;
            }
        }
    }
    return count == 0 ? -1 : sum / count;
}

// Records the round timing of a run as test properties.
void
recordTiming(RoundLog const& log, csf::PeerGroup const& peers)
{
    ::testing::Test::RecordProperty(
        "mean_validated_interval_ms",
        std::to_string(log.meanValidatedInterval(peers[0]->id, 2).count()));
    ::testing::Test::RecordProperty(
        "max_accept_spread_ms", std::to_string(log.maxAcceptSpread(peers.size(), 3).count()));
    ::testing::Test::RecordProperty("mean_open_ms", std::to_string(meanField(peers, "open_ms")));
    ::testing::Test::RecordProperty(
        "mean_establish_ms", std::to_string(meanField(peers, "establish_ms")));
}

// Spreads the peers' heartbeats evenly across one heartbeat period.
void
spreadHeartbeats(csf::PeerGroup& peers, ConsensusParms const& parms)
{
    for (std::size_t i = 0; i < peers.size(); ++i)
        peers[i]->timerPhase = parms.ledgerGRANULARITY * i / peers.size();
}

// Turns [consensus] fast_rounds on for every peer.
void
fastRounds(csf::PeerGroup const& peers)
{
    for (csf::Peer* p : peers)
        p->consensusParms.fastRounds = true;
}

// Cuts the last peer off when it accepts `cutAt` and reconnects it when
// the first peer accepts the next ledger.
struct MissOneRound
{
    csf::PeerGroup& others;
    csf::PeerGroup& loner;
    std::uint32_t cutAt;
    bool cut = false;
    bool healed = false;

    template <class E>
    void
    on(csf::PeerID, csf::SimTime, E const&)
    {
    }

    void
    on(csf::PeerID who, csf::SimTime, csf::AcceptLedger const& e)
    {
        auto const seq = static_cast<std::uint32_t>(e.ledger.seq());
        if (!cut && who == loner[0]->id && seq == cutAt)
        {
            cut = true;
            loner.disconnect(others);
        }
        else if (cut && !healed && who == others[0]->id && seq == cutAt + 1)
        {
            healed = true;
            loner.connect(others, std::chrono::milliseconds{20});
        }
    }
};

// Records the submitted transactions, when each first reached a peer's
// accepted ledger, and the ones each peer left out of its initial position.
struct TxLog
{
    std::map<csf::Tx::ID, csf::SimTime> submittedAt;
    std::map<csf::Tx::ID, csf::SimTime> firstAcceptedAt;
    // (sequence being closed, transactions left out) for every close of every peer
    std::vector<std::pair<std::uint32_t, csf::TxSetType>> young;
    // (ledger closed on, initial position) for every close of every peer
    std::vector<std::pair<csf::Ledger, csf::TxSetType>> positions;
    // Every ledger a peer accepted, by ID
    std::map<csf::Ledger::ID, csf::Ledger> accepted;

    template <class E>
    void
    on(csf::PeerID, csf::SimTime, E const&)
    {
    }

    void
    on(csf::PeerID, csf::SimTime when, csf::SubmitTx const& e)
    {
        submittedAt.emplace(e.tx.id(), when);
    }

    void
    on(csf::PeerID, csf::SimTime, csf::CloseLedger const& e)
    {
        if (!e.young.empty())
            young.emplace_back(static_cast<std::uint32_t>(e.prevLedger.seq()) + 1, e.young);
        positions.emplace_back(e.prevLedger, e.txs);
    }

    void
    on(csf::PeerID, csf::SimTime when, csf::AcceptLedger const& e)
    {
        for (csf::Tx const& tx : e.ledger.txs())
            firstAcceptedAt.emplace(tx.id(), when);
        accepted.emplace(e.ledger.id(), e.ledger);
    }

    // Transactions that at least `proposers` initial positions taken on a ledger of `validated`'s
    // chain carried and the next ledger of that chain left out.
    [[nodiscard]] std::size_t
    droppedFromPositions(csf::Ledger const& validated, std::size_t proposers) const
    {
        std::map<csf::Ledger::ID, std::map<csf::Tx::ID, std::size_t>> carried;
        for (auto const& [prev, txs] : positions)
        {
            if (prev.seq() >= validated.seq() || validated[prev.seq()] != prev.id())
                continue;
            for (csf::Tx const& tx : txs)
                ++carried[prev.id()][tx.id()];
        }
        std::size_t dropped = 0;
        for (auto const& [prevId, counts] : carried)
        {
            auto const prev = accepted.find(prevId);
            auto const built = prev == accepted.end()
                ? accepted.end()
                : accepted.find(validated[prev->second.seq() + csf::Ledger::Seq{1}]);
            if (built == accepted.end())
                continue;
            dropped += std::ranges::count_if(counts, [&](auto const& c) {
                return c.second >= proposers && !built->second.txs().contains(csf::Tx{c.first});
            });
        }
        return dropped;
    }

    [[nodiscard]] std::size_t
    youngCount() const
    {
        std::size_t count = 0;
        for (auto const& [seq, txs] : young)
            count += txs.size();
        return count;
    }
};

// Every value of an integer field in the peers' Perf consensus lines for
// sequence `from` on.
std::vector<std::int64_t>
fieldValues(csf::PeerGroup const& peers, std::string const& key, std::int64_t from)
{
    std::vector<std::int64_t> values;
    for (csf::Peer const* p : peers)
    {
        for (auto const& line : p->consensusLines)
        {
            auto const fields = parseConsensusLine(line);
            if (asInt(fields, "seq") >= from)
                values.push_back(asInt(fields, key));
        }
    }
    return values;
}

double
mean(std::vector<std::int64_t> const& values)
{
    if (values.empty())
        return -1;
    double sum = 0;
    for (auto const v : values)
        sum += static_cast<double>(v);
    return sum / static_cast<double>(values.size());
}

// Disputes and establish time per round of one relay jitter run.
struct JitterRun
{
    double meanDisputes = 0;
    std::int64_t maxDisputes = 0;
    double meanEstablishMs = 0;
    std::size_t rounds = 0;
    std::size_t batchMessagesLost = 0;
    std::size_t batchesFetched = 0;
    // Initial-position transactions the validated ledger built on that position's ledger left out
    std::size_t positionTxsDropped = 0;
    // Of those, the ones carried by more than 100 - minConsensusPct * 3 / 4 percent of the initial
    // positions, which no consensus can leave out
    std::size_t sharedTxsDropped = 0;
    // Rounds whose avalanche state passed init, and passed mid
    std::size_t avalanchePastInit = 0;
    std::size_t avalanchePastMid = 0;
    // Fewest peer positions any validator held at an accept
    std::int64_t minPeerPositions = -1;
};

// Seven validators on 20 ms links take `tps` transactions per second for
// `load`, each submitted to a random validator; every other validator handles
// each one 0 to 300 ms after it arrives, so at close some hold a transaction
// that others do not yet. The run then goes on for `drain` without load.
// With `spread`, the validators' heartbeats are spread across one period, so
// they do not close at the same instant. `setup` adjusts the peers before the run.
JitterRun
runRelayJitter(
    std::chrono::milliseconds txMinAge,
    std::size_t tps,
    std::chrono::seconds load,
    std::chrono::seconds drain,
    TxLog& txLog,
    bool spread = false,
    std::function<void(csf::PeerGroup&)> const& setup = {})
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    for (Peer* p : peers)
    {
        p->txRelayJitter = 300ms;
        p->txMinAge = txMinAge;
    }
    if (spread)
        spreadHeartbeats(peers, ConsensusParms{});
    if (setup)
        setup(peers);
    RoundLog log;
    sim.collectors.add(log);
    sim.collectors.add(txLog);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    Rate const rate{.count = tps, .duration = 1s};
    auto const submitter = makeSubmitter(
        ConstantDistribution{rate.inv()},
        sim.scheduler.now(),
        sim.scheduler.now() + load,
        selector,
        sim.scheduler,
        sim.rng);
    sim.run(load + drain);
    recordTiming(log, peers);
    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    auto const ends = establishEnds(peers);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired") + ends.count("moved_on"), 0u);
    // No transaction is lost: every peer's last validated ledger holds them all.
    for (Peer const* p : peers)
    {
        for (auto const& [id, at] : txLog.submittedAt)
            EXPECT_TRUE(p->fullyValidatedLedger.txs().contains(Tx{id})) << p->id << " tx " << id;
    }

    // Skip the first two rounds, which start from genesis.
    auto const disputes = fieldValues(peers, "disputes", 3);
    JitterRun run;
    run.meanDisputes = mean(disputes);
    run.maxDisputes = disputes.empty() ? -1 : std::ranges::max(disputes);
    run.meanEstablishMs = mean(fieldValues(peers, "establish_ms", 3));
    run.rounds = disputes.size() / peers.size();
    auto const positions = fieldValues(peers, "peer_positions_at_accept", 3);
    run.minPeerPositions = positions.empty() ? -1 : std::ranges::min(positions);
    for (Peer const* p : peers)
    {
        run.batchMessagesLost += p->batchMessagesLost;
        run.batchesFetched += p->batchesFetched;
        for (auto const& line : p->consensusLines)
        {
            auto const fields = parseConsensusLine(line);
            if (asInt(fields, "seq") < 3)
                continue;
            auto const& state = fields.at("avalanche");
            if (state != "init")
                ++run.avalanchePastInit;
            if (state != "init" && state != "mid")
                ++run.avalanchePastMid;
        }
    }
    ConsensusParms const parms{};
    auto const shared = ((100 - (parms.minConsensusPct * 3 / 4)) * peers.size() / 100) + 1;
    run.positionTxsDropped = txLog.droppedFromPositions(peers[1]->fullyValidatedLedger, 1);
    run.sharedTxsDropped = txLog.droppedFromPositions(peers[1]->fullyValidatedLedger, shared);
    return run;
}

}  // namespace

TEST(ConsensusTimingTest, close_reasons)
{
    using namespace std::chrono_literals;
    ConsensusParms p{};
    p.fastRounds = true;
    beast::Journal const j{beast::Journal::getNullSink()};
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
    EXPECT_EQ(close(true, 10, 0, 0, -10s, 10s, 999ms), std::nullopt);
    EXPECT_EQ(close(true, 10, 3, 3, 3s, 3s, 1s), ConsensusOpenEnd::PeersClosedOrValidated);
    // A ledger stays open for ledgerMinOpen unless more than half of the
    // previous proposers already closed.
    EXPECT_EQ(close(true, 10, 3, 3, 3s, 3s, 999ms), std::nullopt);
    EXPECT_EQ(close(false, 10, 0, 6, 3s, 3s, 999ms), std::nullopt);
    EXPECT_EQ(close(true, 10, 6, 0, 3s, 3s, 1ms), ConsensusOpenEnd::PeersClosedOrValidated);
    EXPECT_EQ(close(false, 10, 0, 0, 3s, 15s, 1s), ConsensusOpenEnd::Idle);
    EXPECT_EQ(close(false, 10, 0, 0, 3s, 14s, 14s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 3s, 3s, 1s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 3s, 3s, 2s), ConsensusOpenEnd::MinClose);
    EXPECT_EQ(close(true, 10, 0, 0, 6s, 6s, 2s), std::nullopt);
    EXPECT_EQ(close(true, 10, 0, 0, 6s, 6s, 3s), ConsensusOpenEnd::PrevRound);
}

// Event checks start at least the interval apart, and a request while one is
// pending is absorbed by it.
TEST(ConsensusTimingTest, check_throttle)
{
    using namespace std::chrono_literals;
    ConsensusCheckThrottle throttle{50ms};
    ConsensusCheckThrottle::time_point const t0{};

    EXPECT_EQ(throttle.request(t0), 0ms);
    EXPECT_EQ(throttle.request(t0 + 1ms), std::nullopt);
    throttle.started(t0 + 2ms);
    // The next check waits until 50 ms after the last one started.
    EXPECT_EQ(throttle.request(t0 + 12ms), 40ms);
    EXPECT_EQ(throttle.request(t0 + 13ms), std::nullopt);
    throttle.started(t0 + 52ms);
    EXPECT_EQ(throttle.request(t0 + 200ms), 0ms);
}

TEST(ConsensusTimingTest, perf_line_fields)
{
    using namespace csf;
    using namespace std::chrono;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(5);
    fastRounds(peers);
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
                  "close_wait_ms",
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
            EXPECT_EQ(asInt(fields, "close_wait_ms"), 0);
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
        // Every proposer of the first round agrees, so establish ends
        // without waiting for ledgerMinConsensus.
        EXPECT_EQ(second.at("establish_ended_by"), "consensus");
        EXPECT_EQ(second.at("avalanche"), "init");
        EXPECT_EQ(asInt(second, "avalanche_pct"), 50);
    }
}

// Seven peers on a LAN validate every ledger, and the rounds are shorter
// than when only a one second heartbeat drove the phases.
TEST(ConsensusTimingTest, lan_round_time)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    // A one second heartbeat gave 3000 ms: a tick to close, two to pass
    // ledgerMinConsensus.
    EXPECT_LT(log.meanValidatedInterval(peers[0]->id, 2), 2500ms);
    auto const ends = establishEnds(peers);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired") + ends.count("moved_on"), 0u);
}

// Scenario (i): heartbeats offset across the whole period. Proposals trigger
// checks, so late peers close and accept with the others instead of on their
// own tick.
TEST(ConsensusTimingTest, heartbeat_phase_offsets)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    spreadHeartbeats(peers, parms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    EXPECT_LE(log.maxAcceptSpread(peers.size(), 3), 300ms);
    auto const ends = establishEnds(peers);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired") + ends.count("moved_on"), 0u);
}

// Scenario (ii): one validator has slow links and builds ledgers slowly.
TEST(ConsensusTimingTest, slow_validator)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup fast = sim.createGroup(6);
    PeerGroup slow = sim.createGroup(1);
    PeerGroup network = fast + slow;
    fastRounds(network);
    network.trust(network);
    fast.connect(fast, 20ms);
    slow.connect(fast, 300ms);
    slow[0]->delays.ledgerAccept = 500ms;
    spreadHeartbeats(network, parms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector = makeSelector(
        network.begin(), network.end(), std::vector<double>(network.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);
    recordTiming(log, network);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : fast)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    auto const ends = establishEnds(network);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired"), 0u);
}

// Scenario (iii): one validator misses every message of one round.
TEST(ConsensusTimingTest, missed_round_proposals)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup others = sim.createGroup(6);
    PeerGroup loner = sim.createGroup(1);
    PeerGroup network = others + loner;
    fastRounds(network);
    network.trustAndConnect(network, 20ms);
    spreadHeartbeats(network, parms);
    RoundLog log;
    sim.collectors.add(log);
    MissOneRound miss{.others = others, .loner = loner, .cutAt = 5};
    sim.collectors.add(miss);

    auto selector = makeSelector(
        network.begin(), network.end(), std::vector<double>(network.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);
    recordTiming(log, network);

    EXPECT_TRUE(miss.cut && miss.healed);
    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : others)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    // The loner rejoins: it fully validates ledgers near the others' last one.
    auto const lonerLast = log.validated[loner[0]->id].back();
    EXPECT_GE(lonerLast + 1, log.validated[others[0]->id].back());
    auto const ends = establishEnds(network);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired"), 0u);
}

// Scenario (iv): five of seven validators are cut off from the other two,
// then the partition heals.
TEST(ConsensusTimingTest, partition_heals)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup five = sim.createGroup(5);
    PeerGroup two = sim.createGroup(2);
    PeerGroup network = five + two;
    fastRounds(network);
    network.trustAndConnect(network, 20ms);
    spreadHeartbeats(network, parms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector = makeSelector(
        network.begin(), network.end(), std::vector<double>(network.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 90s);
    sim.scheduler.in(15s, [&] { five.disconnect(two); });
    sim.scheduler.in(35s, [&] { five.connect(two, 20ms); });
    sim.run(90s);
    recordTiming(log, network);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    // Every peer fully validates again after the heal.
    auto const last = log.validated[five[0]->id].back();
    for (Peer const* p : network)
    {
        ASSERT_FALSE(log.validated[p->id].empty());
        EXPECT_GE(log.validated[p->id].back() + 1, last) << p->id;
    }
}

// When every proposer of the previous round has a position and 80 percent
// agree, establish ends without waiting for ledgerMinConsensus.
TEST(ConsensusTimingTest, all_present_skips_floor)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 30s);
    sim.run(30s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
    {
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
        // The first round has no previous proposers.
        for (std::size_t i = 1; i < p->consensusLines.size(); ++i)
        {
            auto const fields = parseConsensusLine(p->consensusLines[i]);
            SCOPED_TRACE(p->consensusLines[i]);
            EXPECT_LT(asInt(fields, "establish_ms"), parms.ledgerMinConsensus.count());
            EXPECT_EQ(fields.at("establish_ended_by"), "consensus");
        }
    }
}

// A round missing one of the previous round's proposers still waits for
// ledgerMinConsensus.
TEST(ConsensusTimingTest, missing_proposer_keeps_floor)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup others = sim.createGroup(6);
    PeerGroup gone = sim.createGroup(1);
    PeerGroup network = others + gone;
    fastRounds(network);
    network.trustAndConnect(network, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(others.begin(), others.end(), std::vector<double>(others.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 30s);
    sim.scheduler.in(10s, [&] { gone.disconnect(others); });
    sim.run(30s);

    EXPECT_EQ(sim.branches(), 1u);
    std::size_t waited = 0;
    for (Peer const* p : others)
    {
        for (auto const& line : p->consensusLines)
        {
            auto const fields = parseConsensusLine(line);
            if (asInt(fields, "proposers_prev") == 6 &&
                asInt(fields, "peer_positions_at_accept") == 5)
            {
                SCOPED_TRACE(line);
                ++waited;
                EXPECT_GE(asInt(fields, "establish_ms"), parms.ledgerMinConsensus.count());
                EXPECT_EQ(fields.at("establish_ended_by"), "minconsensus_floor");
            }
        }
    }
    EXPECT_GE(waited, others.size());
}

// Two validators whose UNL is the other two plus three of the majority build
// a different ledger and fall behind. While they only observe they wait for
// 3/4 of the previous proposers, not ledgerMinConsensus, so they catch up
// with a network that closes ledgers faster than ledgerMinConsensus.
TEST(ConsensusTimingTest, behind_observer_catches_up)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup minority = sim.createGroup(2);
    PeerGroup const majorityA = sim.createGroup(3);
    PeerGroup const majorityB = sim.createGroup(5);
    PeerGroup majority = majorityA + majorityB;
    fastRounds(minority + majority);
    minority.trustAndConnect(minority + majorityA, 50ms);
    majority.trustAndConnect(majority, 50ms);

    sim.run(1);
    for (Peer* peer : (minority + majorityA))
        peer->openTxs.insert(Tx{0});
    for (Peer* peer : majorityB)
        peer->openTxs.insert(Tx{1});
    sim.run(30s);

    EXPECT_EQ(sim.branches(), 1u);
    auto const majoritySeq = majority[0]->fullyValidatedLedger.seq();
    EXPECT_GE(majoritySeq, Ledger::Seq{10});
    for (Peer const* p : minority)
        EXPECT_GE(p->fullyValidatedLedger.seq() + Ledger::Seq{1}, majoritySeq) << p->id;
}

namespace {
// Seven validators (quorum 6) boot a ledger file: a fully validated ledger past
// genesis that closed an hour ago. Five start at once and accept the next
// ledger before the last two start `lateBy` later. Five full validations are
// short of quorum, so nothing validates until a late starter proposes, and it
// proposes only after it accepts a ledger as an observer in step with the five.
void
lateStartersJoin(csf::SimDuration lateBy)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup early = sim.createGroup(5);
    PeerGroup late = sim.createGroup(2);
    PeerGroup network = early + late;
    fastRounds(network);
    network.trustAndConnect(network, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    Ledger const genesis{Ledger::MakeGenesis{}};
    Ledger const seed = sim.oracle.accept(
        genesis, TxSetType{}, genesis.closeTimeResolution(), (*early.begin())->now() - 1h);
    for (Peer* p : network)
    {
        p->ledgers[seed.id()] = seed;
        p->lastClosedLedger = seed;
        p->fullyValidatedLedger = seed;
    }
    auto const start = sim.scheduler.now();
    for (Peer* p : early)
        p->start();
    sim.scheduler.in(lateBy, [&late] {
        for (Peer* p : late)
            p->start();
    });
    sim.scheduler.stepFor(60s);

    // Each of the five accepted a ledger before the late starters started.
    ASSERT_FALSE(log.acceptedAt.empty());
    auto const& firstAccepts = log.acceptedAt.begin()->second;
    for (Peer const* p : early)
    {
        auto const it = firstAccepts.find(p->id);
        ASSERT_NE(it, firstAccepts.end()) << p->id;
        EXPECT_LT(it->second, start + lateBy) << p->id;
    }
    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : network)
        EXPECT_GE(p->fullyValidatedLedger.seq(), seed.seq() + Ledger::Seq{10}) << p->id;
}
}  // namespace

TEST(ConsensusTimingTest, late_starters_join_after_one_ledger)
{
    using namespace std::chrono_literals;
    lateStartersJoin(3500ms);
}

TEST(ConsensusTimingTest, late_starters_join_after_several_ledgers)
{
    using namespace std::chrono_literals;
    lateStartersJoin(10s);
}

// A dispute's required agreement rises with avalanche rounds: two rounds at
// 50 percent, then 65, then 70, then 95; checks between rounds keep it.
TEST(ConsensusTimingTest, avalanche_thresholds_by_round)
{
    using Dispute = DisputedTx<csf::Tx, csf::PeerID>;
    ConsensusParms const p{};
    Dispute dispute{csf::Tx{1}, true, 10, beast::Journal{beast::Journal::getNullSink()}};
    // Nine of ten peers vote yes: 90 percent support with our vote.
    for (std::uint32_t i = 0; i < 10; ++i)
        (void)dispute.setVote(csf::PeerID{i}, i != 0);

    std::vector<std::size_t> required;
    for (std::size_t round = 1; round <= 9; ++round)
    {
        (void)dispute.updateVote(avalanchePercent(round, p), true, p, true);
        // Checks between rounds do not move the state.
        for (int check = 0; check < 5; ++check)
            (void)dispute.updateVote(avalanchePercent(round, p), true, p, false);
        required.push_back(p.avalancheCutoffs.at(dispute.avalancheState()).consensusPct);
    }
    EXPECT_EQ(required, (std::vector<std::size_t>{50, 65, 65, 70, 70, 70, 70, 95, 95}));
}

// A disputed transaction that four of seven validators hold, where the other
// three only trust each other: the four drop it once the avalanche round
// raises the threshold to 65 percent, without waiting on the clock.
TEST(ConsensusTimingTest, dispute_resolves_by_round)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup holders = sim.createGroup(4);
    PeerGroup island = sim.createGroup(3);
    PeerGroup network = holders + island;
    fastRounds(network);
    holders.trust(network);
    island.trust(island);
    network.connect(network, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    // Rounds without a dispute set the previous round's proposers.
    sim.run(3);
    for (Peer* p : holders)
        p->openTxs.insert(Tx{42});
    sim.run(1);
    recordTiming(log, network);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : holders)
    {
        auto const fields = parseConsensusLine(p->consensusLines.back());
        SCOPED_TRACE(p->consensusLines.back());
        EXPECT_EQ(fields.at("establish_ended_by"), "consensus");
        // Round 1 at the first check; round 2 when avRoundTimeout passes and
        // 65 percent drops the transaction; round 3 when the holders' new
        // proposals raise the median proposal sequence.
        EXPECT_EQ(asInt(fields, "avalanche_rounds"), 3);
        EXPECT_EQ(fields.at("avalanche"), "mid");
        EXPECT_EQ(asInt(fields, "avalanche_pct"), 65);
        EXPECT_EQ(asInt(fields, "position_updates"), 1);
        // The clock-driven threshold reached 65 percent only after 2500 ms.
        EXPECT_LT(asInt(fields, "establish_ms"), 1500);
        EXPECT_FALSE(p->lastClosedLedger.txs().contains(Tx{42}));
    }
    auto const ends = establishEnds(network);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired"), 0u);
}

// Seven validators with ledgerMinOpen lowered to 100 ms close more than three
// ledgers a second, so each signs consecutive validations with equal sign
// times. Every validation is current and every ledger is fully validated for
// 600 seconds.
TEST(ConsensusTimingTest, sub_second_cadence_validates_every_ledger)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    for (Peer* p : peers)
        p->consensusParms.ledgerMinOpen = 100ms;
    peers.trustAndConnect(peers, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 600s);
    sim.run(600s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
    {
        EXPECT_EQ(p->staleValidations, 0u) << p->id;
        EXPECT_TRUE(log.everyRoundValidated(p->id, 1800)) << p->id;
    }
    EXPECT_LT(log.meanValidatedInterval(peers[0]->id, 2), 1000ms / 3);
}

// With relay jitter, a validator's initial position holds only transactions
// the network first saw at least txMinAgeAtClose before close. Every validator
// measures that age from the same relayed time and holds them all by then, so
// the positions agree; without the rule every round carries the transactions
// still in flight at close.
TEST(ConsensusTimingTest, relay_jitter_disputes)
{
    using namespace std::chrono_literals;
    ConsensusParms const parms{};

    TxLog beforeTxs;
    auto const before = runRelayJitter(0ms, 200, 60s, 10s, beforeTxs);
    TxLog afterTxs;
    auto const after = runRelayJitter(parms.txMinAgeAtClose, 200, 60s, 10s, afterTxs);

    ::testing::Test::RecordProperty("before_mean_disputes", std::to_string(before.meanDisputes));
    ::testing::Test::RecordProperty("before_max_disputes", std::to_string(before.maxDisputes));
    ::testing::Test::RecordProperty(
        "before_mean_establish_ms", std::to_string(before.meanEstablishMs));
    ::testing::Test::RecordProperty("after_mean_disputes", std::to_string(after.meanDisputes));
    ::testing::Test::RecordProperty("after_max_disputes", std::to_string(after.maxDisputes));
    ::testing::Test::RecordProperty(
        "after_mean_establish_ms", std::to_string(after.meanEstablishMs));
    ::testing::Test::RecordProperty("after_young_deferred", std::to_string(afterTxs.youngCount()));

    EXPECT_GE(before.rounds, 20u);
    EXPECT_GE(after.rounds, 20u);
    // Without the rule a round carries the transactions in flight at close.
    EXPECT_GE(before.meanDisputes, 10.0);
    EXPECT_EQ(beforeTxs.youngCount(), 0u);
    // With it, under one dispute per round on average.
    EXPECT_LT(after.meanDisputes, 1.0);
    EXPECT_GT(afterTxs.youngCount(), 0u);
    EXPECT_LE(after.meanEstablishMs, before.meanEstablishMs);
}

// Validators that close up to 30 ms apart disagree only on the transactions
// that reach txMinAgeAtClose between their closes.
TEST(ConsensusTimingTest, relay_jitter_disputes_spread_closes)
{
    using namespace std::chrono_literals;
    ConsensusParms const parms{};

    TxLog beforeTxs;
    auto const before = runRelayJitter(0ms, 200, 60s, 10s, beforeTxs, true);
    TxLog afterTxs;
    auto const after = runRelayJitter(parms.txMinAgeAtClose, 200, 60s, 10s, afterTxs, true);

    ::testing::Test::RecordProperty("before_mean_disputes", std::to_string(before.meanDisputes));
    ::testing::Test::RecordProperty(
        "before_mean_establish_ms", std::to_string(before.meanEstablishMs));
    ::testing::Test::RecordProperty("after_mean_disputes", std::to_string(after.meanDisputes));
    ::testing::Test::RecordProperty("after_max_disputes", std::to_string(after.maxDisputes));
    ::testing::Test::RecordProperty(
        "after_mean_establish_ms", std::to_string(after.meanEstablishMs));

    EXPECT_GE(before.meanDisputes, 10.0);
    // 200 tx/s over closes up to 30 ms apart: at most six per round.
    EXPECT_LE(after.maxDisputes, 6);
    EXPECT_LT(after.meanDisputes * 5, before.meanDisputes);
    EXPECT_LE(after.meanEstablishMs, before.meanEstablishMs);
}

// A transaction younger than txMinAgeAtClose at close is left out of the
// initial position and goes into a later ledger: none is lost, and under a
// steady load none waits more than one extra round.
TEST(ConsensusTimingTest, young_tx_in_later_ledger)
{
    using namespace std::chrono_literals;
    ConsensusParms const parms{};

    TxLog txs;
    auto const run = runRelayJitter(parms.txMinAgeAtClose, 200, 30s, 10s, txs);
    EXPECT_GE(run.rounds, 10u);
    ASSERT_GT(txs.youngCount(), 0u);

    std::chrono::milliseconds slowest{0};
    for (auto const& [id, submitted] : txs.submittedAt)
    {
        auto const it = txs.firstAcceptedAt.find(id);
        ASSERT_NE(it, txs.firstAcceptedAt.end()) << id;
        // The first rounds have no previous proposers and wait out ledgerMinConsensus.
        if (submitted < csf::SimTime{} + 3s)
            continue;
        slowest = std::max(
            slowest, std::chrono::duration_cast<std::chrono::milliseconds>(it->second - submitted));
    }
    ::testing::Test::RecordProperty("slowest_inclusion_ms", std::to_string(slowest.count()));

    for (auto const& [seq, left] : txs.young)
    {
        for (csf::Tx const& tx : left)
        {
            // Every left-out transaction reached a ledger.
            EXPECT_TRUE(txs.submittedAt.contains(tx.id()));
            EXPECT_TRUE(txs.firstAcceptedAt.contains(tx.id())) << seq << " tx " << tx.id();
        }
    }
    // A transaction waits at most for txMinAgeAtClose, the close after it
    // (rounds take about 1.25 s) and that round's establish and accept.
    EXPECT_LT(slowest, parms.txMinAgeAtClose + 2000ms);
}

// With transaction batches a position names only certified batches sealed before the closing
// ledger opened, which every validator holds by then: no transaction in flight at close is
// disputed, even with 5 percent of batch messages lost and one author 200 ms slower than the rest.
// The same load relayed one transaction at a time disputes the transactions in flight, and K4's
// first-seen age leaves a few.
TEST(ConsensusTimingTest, batch_positions_no_in_flight_disputes)
{
    using namespace std::chrono_literals;
    ConsensusParms const parms{};

    TxLog beforeTxs;
    auto const before = runRelayJitter(0ms, 200, 60s, 10s, beforeTxs, true);
    TxLog ageTxs;
    auto const age = runRelayJitter(parms.txMinAgeAtClose, 200, 60s, 10s, ageTxs, true);
    TxLog batchTxs;
    auto const batches =
        runRelayJitter(0ms, 200, 60s, 10s, batchTxs, true, [](csf::PeerGroup& peers) {
            for (csf::Peer* p : peers)
            {
                p->batchMode = true;
                p->batchLoss = 0.05;
            }
            (*peers.begin())->batchSendDelay = 200ms;
        });

    for (auto const& [name, run] :
         {std::pair{"before", before}, std::pair{"age", age}, std::pair{"batches", batches}})
    {
        ::testing::Test::RecordProperty(
            std::string{name} + "_mean_disputes", std::to_string(run.meanDisputes));
        ::testing::Test::RecordProperty(
            std::string{name} + "_max_disputes", std::to_string(run.maxDisputes));
        ::testing::Test::RecordProperty(
            std::string{name} + "_mean_establish_ms", std::to_string(run.meanEstablishMs));
        ::testing::Test::RecordProperty(std::string{name} + "_rounds", std::to_string(run.rounds));
    }
    ::testing::Test::RecordProperty("batches_lost", std::to_string(batches.batchMessagesLost));
    ::testing::Test::RecordProperty("batches_fetched", std::to_string(batches.batchesFetched));

    EXPECT_GE(before.meanDisputes, 10.0);
    EXPECT_GE(batches.rounds, 20u);
    EXPECT_EQ(batches.maxDisputes, 0);
    // Losses happened and the fetch path recovered them.
    EXPECT_GT(batches.batchMessagesLost, 0u);
    EXPECT_GT(batches.batchesFetched, 0u);
    EXPECT_LE(batches.meanEstablishMs, before.meanEstablishMs);
}

namespace {

// Runs the batch scenario of batch_positions_no_in_flight_disputes (every peer in batch mode,
// 5 percent of batch messages lost) with `skew` applied to the peers, and records the run.
JitterRun
runBatchSkew(std::function<void(csf::PeerGroup&)> const& skew)
{
    using namespace std::chrono_literals;
    TxLog txs;
    auto const run = runRelayJitter(0ms, 200, 60s, 10s, txs, true, [&skew](csf::PeerGroup& peers) {
        for (csf::Peer* p : peers)
        {
            p->batchMode = true;
            p->batchLoss = 0.05;
        }
        skew(peers);
    });
    ::testing::Test::RecordProperty("mean_disputes", std::to_string(run.meanDisputes));
    ::testing::Test::RecordProperty("mean_establish_ms", std::to_string(run.meanEstablishMs));
    ::testing::Test::RecordProperty("rounds", std::to_string(run.rounds));
    ::testing::Test::RecordProperty("position_txs_dropped", std::to_string(run.positionTxsDropped));
    ::testing::Test::RecordProperty("shared_txs_dropped", std::to_string(run.sharedTxsDropped));
    ::testing::Test::RecordProperty("avalanche_past_init", std::to_string(run.avalanchePastInit));
    ::testing::Test::RecordProperty("avalanche_past_mid", std::to_string(run.avalanchePastMid));
    ::testing::Test::RecordProperty("min_peer_positions", std::to_string(run.minPeerPositions));
    return run;
}

// Every 5 s the peer's next accept takes 3 s: it closes late, holding batches the others did not
// hold at their close, and the batches it seals meanwhile name the ledger it still has open.
struct SlowAccepts
{
    csf::Peer* peer;

    void
    operator()() const
    {
        using namespace std::chrono_literals;
        peer->delays.ledgerAccept = 3000ms;
        peer->scheduler.in(1s, [p = peer] { p->delays.ledgerAccept = 0ms; });
        peer->scheduler.in(5s, *this);
    }
};

}  // namespace

// Three validators accept a ledger 3 s late every 5 s, so they close later than the other four
// with more certified batches, sealed before the closing ledger opened. Three of seven positions
// carry those transactions, so no consensus can form without them and every validator holding
// their batches adopts them: none is left out, and no round's avalanche reaches its late state.
TEST(ConsensusTimingTest, batch_positions_adopt_slow_accept)
{
    using namespace std::chrono_literals;
    auto const run = runBatchSkew([](csf::PeerGroup& peers) {
        for (std::size_t i = 0; i < 3; ++i)
            peers[i]->scheduler.in(5s, SlowAccepts{peers[i]});
    });
    EXPECT_GE(run.rounds, 20u);
    EXPECT_EQ(run.sharedTxsDropped, 0u);
    EXPECT_EQ(run.avalanchePastMid, 0u);
}

// One author's batch and acknowledgement messages leave it 3 s late, so its batches reach the
// others a ledger or more after they were sealed and land between their closes.
TEST(ConsensusTimingTest, batch_positions_adopt_late_batches)
{
    using namespace std::chrono_literals;
    auto const run = runBatchSkew([](csf::PeerGroup& peers) { peers[0]->batchSendDelay = 3000ms; });
    EXPECT_GE(run.rounds, 20u);
    EXPECT_EQ(run.sharedTxsDropped, 0u);
    EXPECT_EQ(run.avalanchePastMid, 0u);
}

// Three validators hold each batch they receive 800 ms after it arrives, as their check job waits
// under load, so the other validators' acknowledgements certify most batches there before they
// are held. Each closes once it holds the certified batches sealed before the closing ledger
// opened, waiting up to ledgerMaxCloseWait: the positions agree and no round's avalanche passes
// init.
TEST(ConsensusTimingTest, batch_positions_slow_check)
{
    using namespace std::chrono_literals;
    auto const run = runBatchSkew([](csf::PeerGroup& peers) {
        for (std::size_t i = 4; i < peers.size(); ++i)
            peers[i]->batchCheckDelay = 800ms;
    });
    EXPECT_GE(run.rounds, 20u);
    EXPECT_EQ(run.maxDisputes, 0);
    EXPECT_EQ(run.sharedTxsDropped, 0u);
    EXPECT_EQ(run.avalanchePastInit, 0u);
}

// Seven validators each take 3 s to build every ledger. The next ledger's open phase runs while the
// build does, so a round takes its establish phase plus the build, not the open phase as well.
TEST(ConsensusTimingTest, open_phase_overlaps_slow_accept)
{
    using namespace csf;
    using namespace std::chrono_literals;

    auto const accept = 3000ms;
    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    for (Peer* p : peers)
        p->delays.ledgerAccept = accept;
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 120s);
    sim.run(120s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 20)) << p->id;
    auto const establish = std::chrono::milliseconds{
        static_cast<std::int64_t>(mean(fieldValues(peers, "establish_ms", 3)))};
    // Serial phases would take ledgerMinOpen more. A round waits for most peers to build the
    // previous ledger, and their validations arm a check, so it closes within two event checks of
    // them rather than at the next heartbeat.
    EXPECT_LT(
        log.meanValidatedInterval(peers[0]->id, 2),
        accept + establish + (2 * parms.eventCheckInterval));
    auto const ends = establishEnds(peers);
    EXPECT_EQ(ends.count("stalled") + ends.count("expired") + ends.count("moved_on"), 0u);
}

// The batch scenario with every validator taking 3 s to build each ledger: the next ledger closes
// as the builds finish. Batches sealed after a ledger reached consensus name the ledger after the
// next, so the batches the next ledger takes were certified during the build and every validator's
// position holds the same ones.
TEST(ConsensusTimingTest, batch_positions_agree_with_open_phase_overlapping_accept)
{
    using namespace std::chrono_literals;
    auto const run = runBatchSkew([](csf::PeerGroup& peers) {
        for (csf::Peer* p : peers)
            p->delays.ledgerAccept = 3000ms;
    });
    EXPECT_GE(run.rounds, 12u);
    EXPECT_EQ(run.maxDisputes, 0);
    EXPECT_EQ(run.sharedTxsDropped, 0u);
    EXPECT_EQ(run.avalanchePastInit, 0u);
}

// One validator builds each ledger in 0.5 s and six take 3 s, and every validator holds and
// acknowledges a batch 2.5 s after it arrives, as its check jobs queue under load. The fast
// validator's next round has been open since the previous one reached consensus, so its timers
// pass before the batches sealed just before that consensus are certified there; it closes only
// once most of the previous proposers have built the previous ledger, by when it holds the batches
// their positions hold: every position counts at every accept and nothing is disputed. No batch
// message is lost, since a lost batch fetched and checked again takes two check delays and is
// disputed with or without the fast validator.
TEST(ConsensusTimingTest, batch_positions_fast_acceptor_waits_for_builds)
{
    using namespace std::chrono_literals;
    auto const run = runBatchSkew([](csf::PeerGroup& peers) {
        for (csf::Peer* p : peers)
        {
            p->delays.ledgerAccept = 3000ms;
            p->batchCheckDelay = 2500ms;
            p->batchLoss = 0;
        }
        peers[0]->delays.ledgerAccept = 500ms;
    });
    EXPECT_GE(run.rounds, 12u);
    EXPECT_EQ(run.minPeerPositions, 6);
    EXPECT_EQ(run.maxDisputes, 0);
    EXPECT_EQ(run.sharedTxsDropped, 0u);
    EXPECT_EQ(run.avalanchePastInit, 0u);
}

namespace {

// Makes each `slow` peer take `accept` to build the ledger after `at`, once.
struct SlowAcceptOnce
{
    csf::PeerGroup& slow;
    std::uint32_t at;
    std::chrono::milliseconds accept;

    template <class E>
    void
    on(csf::PeerID, csf::SimTime, E const&)
    {
    }

    void
    on(csf::PeerID who, csf::SimTime, csf::AcceptLedger const& e)
    {
        auto const seq = static_cast<std::uint32_t>(e.ledger.seq());
        for (csf::Peer* p : slow)
        {
            if (p->id == who && seq == at)
            {
                p->delays.ledgerAccept = accept;
            }
            else if (p->id == who && seq == at + 1)
            {
                p->delays.ledgerAccept = std::chrono::milliseconds{0};
            }
        }
    }
};

}  // namespace

// Four of seven validators take 20 s to build ledger 6 and three build it at once. The three wait
// for most previous proposers to build ledger 6 before closing ledger 7, but no longer than
// ledgerMaxConsensus from ledger 6's consensus, and the network converges once the four are back.
TEST(ConsensusTimingTest, carried_round_waits_for_builds_up_to_max_consensus)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup const fast = sim.createGroup(3);
    PeerGroup slow = sim.createGroup(4);
    PeerGroup peers = fast + slow;
    fastRounds(peers);
    peers.trustAndConnect(peers, 20ms);
    RoundLog log;
    SlowAcceptOnce slowOnce{.slow = slow, .at = 5, .accept = 20s};
    sim.collectors.add(log);
    sim.collectors.add(slowOnce);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);
    recordTiming(log, peers);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(sim.synchronized());
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_GE(p->fullyValidatedLedger.seq(), Ledger::Seq{14}) << p->id;
    for (Peer const* p : fast)
    {
        auto const it = std::ranges::find_if(p->consensusLines, [](std::string const& line) {
            return asInt(parseConsensusLine(line), "seq") == 7;
        });
        ASSERT_NE(it, p->consensusLines.end()) << p->id;
        auto const open = std::chrono::milliseconds{asInt(parseConsensusLine(*it), "open_ms")};
        EXPECT_GE(open, parms.ledgerMaxConsensus) << *it;
        EXPECT_LT(open, parms.ledgerMaxConsensus + parms.ledgerGRANULARITY) << *it;
    }
}

// With fast_rounds off the avalanche level follows the round's elapsed time over the previous
// round's, at least avMinConsensusTime, as on develop: the holders of a transaction the other three
// lack drop it only once the clock reaches 65 percent, at half of avMinConsensusTime.
TEST(ConsensusTimingTest, fast_rounds_off_avalanche_follows_time)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup holders = sim.createGroup(4);
    PeerGroup island = sim.createGroup(3);
    PeerGroup network = holders + island;
    holders.trust(network);
    island.trust(island);
    network.connect(network, 20ms);

    sim.run(3);
    for (Peer* p : holders)
        p->openTxs.insert(Tx{42});
    sim.run(1);

    EXPECT_EQ(sim.branches(), 1u);
    for (Peer const* p : holders)
    {
        ASSERT_GE(p->consensusLines.size(), 2u);
        auto const fields = parseConsensusLine(p->consensusLines.back());
        auto const prev = parseConsensusLine(p->consensusLines[p->consensusLines.size() - 2]);
        SCOPED_TRACE(p->consensusLines.back());
        auto const establish = asInt(fields, "establish_ms");
        auto const expected =
            std::max<std::int64_t>(asInt(prev, "establish_ms"), parms.avMinConsensusTime.count());
        EXPECT_EQ(asInt(fields, "avalanche_rounds"), 0);
        EXPECT_EQ(asInt(fields, "converge_pct"), establish * 100 / expected);
        EXPECT_GE(establish, parms.avMinConsensusTime.count() / 2);
        EXPECT_FALSE(p->lastClosedLedger.txs().contains(Tx{42}));
    }
}

// With fast_rounds off every round waits for ledgerMinConsensus, as on develop, even when every
// previous proposer already has a position.
TEST(ConsensusTimingTest, fast_rounds_off_keeps_min_consensus_floor)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    peers.trustAndConnect(peers, 20ms);
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 30s);
    sim.run(30s);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
    {
        EXPECT_TRUE(log.everyRoundValidated(p->id, 5)) << p->id;
        for (std::size_t i = 1; i < p->consensusLines.size(); ++i)
        {
            SCOPED_TRACE(p->consensusLines[i]);
            EXPECT_GE(
                asInt(parseConsensusLine(p->consensusLines[i]), "establish_ms"),
                parms.ledgerMinConsensus.count());
        }
    }
}

// With fast_rounds off a round's open phase starts when the round does, after the build, as on
// develop: seven validators that take 3 s to build each ledger keep each ledger open for less than
// the build, and a ledger takes the build and an establish phase of at least ledgerMinConsensus.
TEST(ConsensusTimingTest, fast_rounds_off_open_phase_follows_build)
{
    using namespace csf;
    using namespace std::chrono_literals;

    auto const accept = 3000ms;
    ConsensusParms const parms{};
    Sim sim;
    PeerGroup peers = sim.createGroup(7);
    peers.trustAndConnect(peers, 20ms);
    for (Peer* p : peers)
        p->delays.ledgerAccept = accept;
    RoundLog log;
    sim.collectors.add(log);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 120s);
    sim.run(120s);

    EXPECT_EQ(sim.branches(), 1u);
    EXPECT_TRUE(log.identicalValidatedLedgers());
    for (Peer const* p : peers)
        EXPECT_TRUE(log.everyRoundValidated(p->id, 10)) << p->id;
    for (auto const open : fieldValues(peers, "open_ms", 3))
        EXPECT_LT(open, accept.count());
    EXPECT_GE(log.meanValidatedInterval(peers[0]->id, 2), accept + parms.ledgerMinConsensus);
}

// With fast_rounds off a round on the ledger just built does not wait for the previous proposers to
// build it, as on develop: three validators that build ledger 6 while four take 20 s keep ledger 7
// open for less than ledgerMaxConsensus.
TEST(ConsensusTimingTest, fast_rounds_off_round_does_not_wait_for_builds)
{
    using namespace csf;
    using namespace std::chrono_literals;

    ConsensusParms const parms{};
    Sim sim;
    PeerGroup const fast = sim.createGroup(3);
    PeerGroup slow = sim.createGroup(4);
    PeerGroup peers = fast + slow;
    peers.trustAndConnect(peers, 20ms);
    SlowAcceptOnce slowOnce{.slow = slow, .at = 5, .accept = 20s};
    sim.collectors.add(slowOnce);

    auto selector =
        makeSelector(peers.begin(), peers.end(), std::vector<double>(peers.size(), 1.), sim.rng);
    auto const load = submitLoad(sim, selector, sim.scheduler.now() + 60s);
    sim.run(60s);

    EXPECT_EQ(sim.branches(), 1u);
    for (Peer const* p : fast)
    {
        auto const it = std::ranges::find_if(p->consensusLines, [](std::string const& line) {
            return asInt(parseConsensusLine(line), "seq") == 7;
        });
        ASSERT_NE(it, p->consensusLines.end()) << p->id;
        EXPECT_LT(asInt(parseConsensusLine(*it), "open_ms"), parms.ledgerMaxConsensus.count())
            << *it;
    }
}

namespace {

// Whether `p`'s initial position, built now, holds `tx`.
bool
initialPositionHolds(csf::Peer& p, csf::Tx const& tx)
{
    auto const result = p.onClose(p.lastClosedLedger, p.now(), ConsensusMode::Proposing);
    return result.txns.exists(tx.id());
}

// A transaction the network first saw 400 ms before it reaches the peer.
struct RelayedFirstSeen
{
    // How far before arrival the peer records it first seen
    csf::SimDuration seenBeforeArrival{};
    // Whether the initial position holds it at arrival, and 300 ms later
    bool atArrival = false;
    bool after300ms = false;

    bool
    operator==(RelayedFirstSeen const&) const = default;
};

RelayedFirstSeen
relayedFirstSeen(bool fastRounds)
{
    using namespace csf;
    using namespace std::chrono_literals;

    Sim sim;
    PeerGroup const peers = sim.createGroup(1);
    Peer& p = *peers[0];
    p.consensusParms.fastRounds = fastRounds;
    sim.scheduler.stepFor(1s);
    Tx tx{7};
    auto const arrival = sim.scheduler.now();
    tx.setFirstSeen(arrival - 400ms);
    EXPECT_TRUE(p.handle(tx));
    RelayedFirstSeen out;
    out.seenBeforeArrival = arrival - p.txSeen.at(tx.id());
    out.atArrival = initialPositionHolds(p, tx);
    sim.scheduler.stepFor(300ms);
    out.after300ms = initialPositionHolds(p, tx);
    return out;
}

}  // namespace

// With fast_rounds off a relayed first-seen time is ignored, and the initial position holds every
// open transaction, as on develop.
TEST(ConsensusTimingTest, fast_rounds_off_position_ignores_relayed_first_seen)
{
    EXPECT_EQ(
        relayedFirstSeen(false),
        (RelayedFirstSeen{.seenBeforeArrival{}, .atArrival = true, .after300ms = true}));
}

// With fast_rounds on a transaction joins once the relayed first-seen time is txMinAgeAtClose old.
TEST(ConsensusTimingTest, fast_rounds_on_position_counts_from_relayed_first_seen)
{
    using namespace std::chrono_literals;
    EXPECT_EQ(
        relayedFirstSeen(true),
        (RelayedFirstSeen{.seenBeforeArrival = 400ms, .atArrival = false, .after300ms = true}));
}

namespace {

// Five validators and an observer that trusts and links to them, after one round that sets every
// node's previous proposer count. `holders` of the validators get transactions [0, kTxCount) placed
// straight in their open ledgers, so none relays to the observer, as on a submission node that
// does not apply what it relays. The observer's heartbeat runs `observerPhase` after theirs.
struct ObserverNet
{
    static constexpr std::uint32_t kTxCount = 200;

    csf::Sim sim;
    csf::PeerGroup holders;
    csf::PeerGroup others;
    csf::PeerGroup validators;
    csf::PeerGroup observers;
    csf::Peer& observer;

    ObserverNet(std::size_t holderCount, bool adopt, csf::SimDuration observerPhase)
        : holders{sim.createGroup(holderCount)}
        , others{sim.createGroup(5 - holderCount)}
        , validators{holders + others}
        , observers{sim.createGroup(1)}
        , observer{*observers[0]}
    {
        using namespace std::chrono_literals;
        validators.trustAndConnect(validators, 20ms);
        observers.trust(validators);
        observers.connect(validators, 20ms);
        observer.runAsValidator = false;
        observer.consensusParms.observerAdopt = adopt;
        observer.timerPhase = observerPhase;
        sim.run(1);
        for (csf::Peer* p : holders)
        {
            for (std::uint32_t i = 0; i < kTxCount; ++i)
                p->openTxs.insert(csf::Tx{i});
        }
    }

    // The id of the set the holders close on.
    static csf::TxSet::ID
    heldSetId()
    {
        csf::TxSetType txs;
        for (std::uint32_t i = 0; i < kTxCount; ++i)
            txs.insert(csf::Tx{i});
        return csf::TxSet::calcID(txs);
    }

    // Starts one more round on every node, as Sim::run does, without stepping the scheduler.
    void
    startRound() const
    {
        for (csf::Peer* p : validators + observers)
        {
            p->targetLedgers = p->completedLedgers + 1;
            p->start();
        }
    }
};

// The disputes the peer's last accepted round ended with.
std::int64_t
lastDisputes(csf::Peer const& p)
{
    if (p.consensusLines.empty())
        return -1;
    return asInt(parseConsensusLine(p.consensusLines.back()), "disputes");
}

// The observer's round after all five validators close on the 200 transactions it lacks.
struct ObserverRound
{
    std::int64_t disputes = -1;
    bool sameLedger = false;
    std::size_t branches = 0;
};

ObserverRound
observerRound(bool adopt, csf::SimDuration observerPhase)
{
    ObserverNet net{5, adopt, observerPhase};
    net.sim.run(1);
    auto const& lcl = net.validators[0]->lastClosedLedger;
    return ObserverRound{
        .disputes = lastDisputes(net.observer),
        .sameLedger = net.observer.lastClosedLedger.id() == lcl.id() &&
            lcl.txs().size() == ObserverNet::kTxCount,
        .branches = net.sim.branches(),
    };
}

}  // namespace

// With observer_adopt off the observer disputes every transaction of the validators' set, as on
// develop.
TEST(ConsensusTimingTest, observer_adopt_off_disputes_every_transaction)
{
    auto const round = observerRound(false, csf::SimDuration{});
    EXPECT_EQ(round.disputes, ObserverNet::kTxCount);
    EXPECT_TRUE(round.sameLedger);
    EXPECT_EQ(round.branches, 1u);
}

// With observer_adopt on the observer takes the set every proposer holds, with no disputes.
TEST(ConsensusTimingTest, observer_adopt_on_takes_the_proposers_set)
{
    auto const round = observerRound(true, csf::SimDuration{});
    EXPECT_EQ(round.disputes, 0);
    EXPECT_TRUE(round.sameLedger);
    EXPECT_EQ(round.branches, 1u);
}

// An observer that closes after it acquired the proposers' set takes it at close.
TEST(ConsensusTimingTest, observer_adopt_on_takes_the_set_acquired_before_close)
{
    using namespace std::chrono_literals;
    auto const round = observerRound(true, 500ms);
    EXPECT_EQ(round.disputes, 0);
    EXPECT_TRUE(round.sameLedger);
    EXPECT_EQ(round.branches, 1u);
}

// An observer that already holds the positions of all five proposers takes their set as it
// arrives. The proposals and the set are handed to it directly, the set last.
TEST(ConsensusTimingTest, observer_adopt_on_takes_a_set_that_arrives_after_its_holders)
{
    using namespace std::chrono_literals;
    csf::Sim sim;
    csf::PeerGroup const validators = sim.createGroup(5);
    csf::PeerGroup observers = sim.createGroup(1);
    csf::Peer& observer = *observers[0];
    observers.trust(validators);
    observer.runAsValidator = false;
    observer.consensusParms.observerAdopt = true;
    observer.targetLedgers = 1;
    observer.start();

    csf::TxSetType txs;
    for (std::uint32_t i = 0; i < ObserverNet::kTxCount; ++i)
        txs.insert(csf::Tx{i});
    csf::TxSet const set{txs};
    for (csf::Peer const* v : validators)
    {
        EXPECT_TRUE(observer.handle(
            csf::Proposal(
                observer.lastClosedLedger.id(),
                csf::Proposal::kSeqJoin,
                set.id(),
                observer.now(),
                observer.now(),
                v->id)));
    }
    sim.scheduler.stepFor(100ms);
    ASSERT_EQ(observer.consensus.phase(), ConsensusPhase::Establish);

    EXPECT_TRUE(observer.handle(set));
    auto const state = observer.consensus.getJson(false);
    EXPECT_EQ(state["our_position"]["transaction_hash"].asString(), std::to_string(set.id()));
    EXPECT_FALSE(state.isMember("disputes"));
}

// A set three of five proposers hold is short of minConsensusPct, so the observer keeps its own
// position and disputes, and reaches the set by its votes as the other two do.
TEST(ConsensusTimingTest, observer_adopt_skips_a_set_three_of_five_hold)
{
    using namespace std::chrono_literals;
    ObserverNet net{3, true, csf::SimDuration{}};
    auto const setId = ObserverNet::heldSetId();
    auto const prevLedger = net.observer.lastClosedLedger.id();
    auto const threeHold = [&] {
        if (net.observer.consensus.phase() != ConsensusPhase::Establish ||
            !net.observer.txSets.contains(setId))
            return false;
        auto const it = net.observer.peerPositions.find(prevLedger);
        if (it == net.observer.peerPositions.end())
            return false;
        std::set<csf::PeerID> holding;
        for (auto const& proposal : it->second)
        {
            if (proposal.position() == setId)
                holding.insert(proposal.nodeID());
        }
        return holding.size() == 3;
    };

    net.startRound();
    auto const deadline = net.sim.scheduler.now() + 10s;
    net.sim.scheduler.stepWhile([&] { return !threeHold() && net.sim.scheduler.now() < deadline; });
    ASSERT_TRUE(threeHold());
    auto const state = net.observer.consensus.getJson(false);
    EXPECT_NE(state["our_position"]["transaction_hash"].asString(), std::to_string(setId));
    EXPECT_EQ(state["disputes"].asUInt(), ObserverNet::kTxCount);

    net.sim.scheduler.step();
    EXPECT_EQ(net.observer.lastClosedLedger.id(), net.holders[0]->lastClosedLedger.id());
    EXPECT_EQ(net.sim.branches(), 1u);
}

// A proposing node with observer_adopt on still disputes its way to the set four of its five
// peers hold, so its round ends with a dispute for each transaction it lacked.
TEST(ConsensusTimingTest, observer_adopt_never_applies_to_a_proposer)
{
    ObserverNet net{4, false, csf::SimDuration{}};
    csf::Peer& proposer = *net.others[0];
    proposer.consensusParms.observerAdopt = true;
    net.sim.run(1);
    EXPECT_EQ(lastDisputes(proposer), ObserverNet::kTxCount);
    EXPECT_EQ(proposer.lastClosedLedger.id(), net.holders[0]->lastClosedLedger.id());
    EXPECT_EQ(proposer.lastClosedLedger.txs().size(), ObserverNet::kTxCount);
    EXPECT_EQ(net.sim.branches(), 1u);
}

}  // namespace xrpl::test
