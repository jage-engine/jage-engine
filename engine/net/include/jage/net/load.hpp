#pragma once
#include <cstdint>
#include <string>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// A zone-shaped load on real UDP sockets of this machine (manual 25, "Load"): one server thread at a tick rate, many clients on another.
namespace jage::net {

struct LoadRun {
    std::uint32_t clients = 100;
    std::uint32_t hz = 30;                      // the server's tick and the clients' input rate
    double seconds = 10;                        // measured, once every client connected
    std::uint32_t snapshot_bytes = 450;         // server to each client per tick, unreliable sequenced
    std::uint32_t input_bytes = 40;             // each client to the server per tick, unreliable sequenced
    std::uint32_t event_bytes = 64;             // reliable ordered, both ways, every `event_every` ticks
    std::uint32_t event_every = 10;
    std::uint32_t bandwidth_kbps = 0;           // the per-connection send budget; 0: congestion control alone
    bool ipv6 = false;                          // ::1 instead of 127.0.0.1
    std::uint64_t (*allocations)() = nullptr;   // the calling thread's allocation count, read on the server thread
};

struct LoadReport {
    bool ok = false;
    std::string error;
    std::uint32_t clients = 0, connected = 0, hz = 0;
    double connect_ms = 0;                      // from the first request until the last client connected: a login rush
    std::uint64_t ticks = 0;                    // measured ticks
    double tick_budget_us = 0;
    double server_cpu_us_mean = 0, server_cpu_us_p50 = 0, server_cpu_us_p99 = 0, server_cpu_us_max = 0;  // the server thread's CPU time per tick
    double server_send_kbps = 0, server_receive_kbps = 0;            // UDP payload, all clients
    double server_send_packets = 0, server_receive_packets = 0;      // datagrams per second
    double send_kbps_per_client = 0, receive_kbps_per_client = 0;
    std::uint64_t snapshots_sent = 0, snapshots_received = 0, inputs_sent = 0, inputs_received = 0;
    std::uint64_t events_sent = 0, events_received = 0;              // reliable, both directions, after a drain
    std::uint64_t dropped = 0, disconnects = 0;                     // dropped: by the server from the first measured tick to the drain's end
    std::uint64_t connect_dropped = 0;                               // by the server before every client connected: handshake repeats a slow server answered late
    double allocations_per_tick = -1;           // the server thread's, over the measured ticks; -1: not counted
};

[[nodiscard]] LoadReport run_load(const LoadRun& run);
[[nodiscard]] std::string load_json(const LoadReport& r);

}  // namespace jage::net

JAGE_FP_STRICT_END
