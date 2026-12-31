#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "jage/core/fp_strict.hpp"
#include "jage/replication/view.hpp"

JAGE_FP_STRICT_BEGIN

// The replication bench (manual 27 "Bench"): a predeclared sea scenario, repeats of a fixed
// simulated duration, the server's cost per tick on one core and the bandwidth per client, written as JSON, CSV and an SVG graph.
namespace jage::replication {

struct BenchOptions {
    std::string authority = "off";
    std::uint32_t clients = 400;
    std::uint32_t npcs = 600;
    std::uint32_t hz = 30;
    double seconds = 300;            // simulated seconds per repeat
    std::uint32_t repeats = 3;
    std::string profile = "d21";     // the network simulator profile of every client
    float radius = 200;              // interest enter radius; the leave radius is 1.2 times it
    float area = 1600;               // NPCs and ships start inside a square of this side
    std::uint32_t snapshot_bytes = 1150;
    std::uint32_t budget_kbps = 0;   // the per-connection send budget, 0: congestion control alone
    std::uint64_t seed = 1;
    std::string out;                 // a folder for bench.json, bench.csv and bench.svg; empty: none
    std::string world;               // a world index (world.jageworld): interest in buckets of its chunks; empty: the grid
    bool interest_hash = false;      // hash every tick's interest sets, outside the timed update
    bool wire_hash = false;          // hash every message the server hands its transport, and the server world at the end
    std::uint32_t workers = 0;       // the job pool's threads for the run, the main one included; 0: the pool as the process has it
    bool predict = false;            // clients predict their ships and count corrections; else thin clients
    std::uint32_t push_every = 0;    // ticks between the server's pushes of every ship, which no client predicts; 0 none
    std::string scene = "sea";       // "sea": ships; "ground": walkers on the character motor over a generated streamed world
    bool has_origin = false;
    double origin[3]{0, 0, 0};
    bool world_hash = false;         // hash every tick's world (view.hpp's WorldHasher), outside the timed update
    SessionViewer* viewer = nullptr; // handed every tick after the timed update; it only reads
};

struct BenchSecond {
    std::uint32_t repeat = 0, second = 0;
    double server_ms = 0;            // mean server cost per tick in that second
    double server_ms_max = 0;
    double kbps_per_client = 0;      // snapshot bytes the server sent per connected client
    double interest = 0;
    std::uint32_t connected = 0;
    double corrections_per_client = 0;  // corrections in that second over the clients
};

struct BenchRepeat {
    std::uint64_t violations = 0;
    double authority_ms = 0, authority_p50 = 0, authority_p99 = 0, authority_max = 0;
    double server_ms_mean = 0, server_ms_p50 = 0, server_ms_p99 = 0, server_ms_max = 0;
    double kbps_per_client_mean = 0, kbps_per_client_max = 0;
    double interest_mean = 0;
    double shared_ratio = 0;         // bodies reused per body encoded
    std::uint32_t connected = 0;
    std::uint64_t ghosts = 0, ticks = 0;
    double wall_seconds = 0;
    std::string interest;            // "grid" or "streaming"
    std::string interest_sequence;   // with interest_hash: SHA-256 over every tick, connection and its sorted ghost ids
    std::string wire_sequence;       // with wire_hash: SHA-256 over every message to the transport (client slot, channel, size, bytes)
    std::uint64_t world_hash = 0;    // with wire_hash: ecs::world_hash of the server world after the last tick
    std::uint32_t workers = 1;       // threads the server's snapshots were spread over
    double corrections_per_client_s = 0, corrections_max_client_s = 0;  // predicting clients: mean and busiest client, per second
    double replication_ms = 0;       // of the server's cost per tick, the mean of its replication (receive and send); the rest: transport and simulation
    std::uint64_t resimulated_ticks = 0;  // predicting clients together

    // the server's cost per tick by part, wall-time means adding up to server_ms_mean (manual 27, "Bench")
    double receive_ms = 0, capture_ms = 0, interest_ms = 0, encode_ms = 0, queue_ms = 0, transport_ms = 0, simulation_ms = 0;
    // inside those: the command messages read ahead (in receive_ms), and the sets and the encoding summed over every thread
    double parse_ms = 0, sets_cpu_ms = 0, encode_cpu_ms = 0;
    double slot_visits_per_snapshot = 0;  // ghost entries the snapshot passes walked per snapshot sent
    std::string world_sequence;      // with world_hash: SHA-256 over every tick's world hash, warm-up included
    std::vector<std::uint64_t> world_hashes;
};

struct BenchReport {
    BenchOptions options;
    std::vector<BenchRepeat> repeats;
    std::vector<BenchSecond> series;
    double budget_ms = 0;            // one tick of the base rate
    double load = 0;                 // the worst repeat's mean cost per tick against the budget: under 1 the target holds on one core
    double clients_per_core = 0;     // what the measured cost per client and per NPC allows within the budget, at this NPC count
    bool ok = false;
    bool stopped = false;            // the viewer ended the run early (its window closed)
    std::string error;
};

[[nodiscard]] BenchReport run_bench(const BenchOptions& options);
[[nodiscard]] std::string bench_json(const BenchReport& r);

}  // namespace jage::replication

JAGE_FP_STRICT_END
