#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/FileUtilities.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/DummyScheduler.h>
#include <xrpl/nodestore/Manager.h>
#include <xrpl/nodestore/Types.h>

#include <benchmark/benchmark.h>
#include <benchmarks/libxrpl/nodestore/NodeStoreBench.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Sustained writes of ledger-sized batches through Database::storeDeferred and its writer
// thread, the path a validator's built ledgers take to the backend.
namespace xrpl::node_store {
namespace {

// About 40,000 Payments of a 4 s ledger at 10,000 tx/s, at ~3.8 objects each.
constexpr std::size_t kLedgerObjects = 150'000;

// Ledgers written in the timed part.
constexpr std::size_t kLedgers = 6;

// The burst [node_size] huge gives the backend.
constexpr std::size_t kBurstMegabytes = 48;

// Batches of `kLedgerObjects` from key space `prefix`, starting at sequence index `start`.
std::vector<Batch>
makeLedgers(std::uint8_t prefix, std::size_t count, std::size_t start)
{
    std::vector<Batch> ledgers;
    ledgers.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        ledgers.push_back(makePool(prefix, kLedgerObjects, start + (i * kLedgerObjects)));
    return ledgers;
}

// Prefills `prefillLedgers` ledgers one at a time, then times `kLedgers` more from deferral
// until the database is closed, so the backend's last commit is counted. A larger prefill gives
// NuDB more buckets, so each commit touches more distinct buckets, as a validator's store does.
// objects_per_s is the timed window; sustained_objects_per_s is the prefill's write time, which
// averages over the backend's slow phases (NuDB throttling, RocksDB compaction).
void
runLedgerWrite(benchmark::State& state, std::string const& config, std::size_t prefillLedgers)
{
    beast::Journal const journal{beast::Journal::getNullSink()};
    std::size_t written = 0;
    double prefillSeconds = 0;
    for (auto const _ : state)
    {
        TempDir const dir;
        DummyScheduler scheduler;
        Section params = parseConfig(config);
        params.set("path", dir.path());
        auto db = Manager::instance().makeDatabase(
            megabytes(kBurstMegabytes), scheduler, 1, params, journal);

        std::uint32_t seq = 2;
        for (std::size_t i = 0; i < prefillLedgers; ++i)
        {
            auto ledger = makePool(1, kLedgerObjects, i * kLedgerObjects);
            auto const ledgerStart = std::chrono::steady_clock::now();
            db->storeDeferred(std::move(ledger), seq++);
            db->waitDeferredWrites();
            prefillSeconds +=
                std::chrono::duration<double>(std::chrono::steady_clock::now() - ledgerStart)
                    .count();
        }

        auto ledgers = makeLedgers(1, kLedgers, prefillLedgers * kLedgerObjects);
        auto const start = std::chrono::steady_clock::now();
        for (auto& ledger : ledgers)
            db->storeDeferred(std::move(ledger), seq++);
        db->waitDeferredWrites();
        db.reset();
        state.SetIterationTime(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        written += kLedgers * kLedgerObjects;
    }
    state.counters["objects_per_s"] =
        benchmark::Counter(static_cast<double>(written), benchmark::Counter::kIsRate);
    if (prefillSeconds > 0)
    {
        state.counters["sustained_objects_per_s"] =
            static_cast<double>(state.iterations() * prefillLedgers * kLedgerObjects) /
            prefillSeconds;
    }
}

// The production backends, RocksDB as xrpld configures it at [node_size] huge when its keys are
// unset, NuDB at larger block sizes, and NuDB split over several stores.
std::vector<BackendConfig> const&
ledgerWriteConfigs()
{
    static std::vector<BackendConfig> const kConfigs = [] {
        std::vector<BackendConfig> configs = backendConfigs();
        configs.push_back(
            {.name = "rocksdb-huge", .config = "type=rocksdb,cache_mb=128,filter_bits=10"});
        configs.push_back({.name = "nudb-block:16k", .config = "type=nudb,nudb_block_size=16384"});
        configs.push_back({.name = "nudb-block:32k", .config = "type=nudb,nudb_block_size=32768"});
        configs.push_back({.name = "nudb-shards:4", .config = "type=nudb,shards=4"});
        configs.push_back({.name = "nudb-shards:8", .config = "type=nudb,shards=8"});
        configs.push_back({.name = "nudb-shards:16", .config = "type=nudb,shards=16"});
        return configs;
    }();
    return kConfigs;
}

[[maybe_unused]] bool const kRegistered = [] {
    for (auto const& bc : ledgerWriteConfigs())
    {
        for (std::size_t const prefill : {10uz, 40uz, 240uz})
        {
            std::string const config = bc.config;
            benchmark::RegisterBenchmark(
                std::string{"BM_LedgerWrite/"} + bc.name + "/prefill:" + std::to_string(prefill),
                [config, prefill](benchmark::State& state) {
                    runLedgerWrite(state, config, prefill);
                })
                ->Iterations(1)
                ->UseManualTime()
                ->Unit(benchmark::kSecond);
        }
    }
    return true;
}();

}  // namespace
}  // namespace xrpl::node_store
