#pragma once
#include <cstdint>
#include <array>
#include <functional>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/rng.hpp"
#include "jage/net/link.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The network simulator (manual 25): wraps any link and impairs both directions; tests, the editor and `jage net simulate`.
namespace jage::net {

struct SimProfile {
    double latency_ms = 0;         // one way
    double jitter_ms = 0;          // uniform extra delay in [0, jitter); never reorders on its own
    double loss = 0;               // independent loss probability per datagram
    double burst_loss = 0;         // Gilbert-Elliott: probability per datagram to enter the lossy state
    double burst_length = 4;       // mean datagrams in the lossy state, all dropped there
    double duplicate = 0;          // probability a datagram arrives twice
    double reorder = 0;            // probability a datagram is held back by `reorder_ms`
    double reorder_ms = 20;
    double bandwidth_kbps = 0;     // serialisation rate; 0: unlimited
    std::uint32_t queue_bytes = 64 * 1024;  // the bottleneck queue; a full queue drops at the tail
};

// Named profiles: none, lan, wifi, d21 (100 ms RTT, 2 percent loss), mobile, congested, hostile.
[[nodiscard]] bool sim_profile(std::string_view name, SimProfile& out);
[[nodiscard]] std::span<const std::string_view> sim_profile_names() noexcept;

// Both ways of a connection behind the simulator: each way's profile and the seed of its dice.
struct SimPath {
    SimProfile outgoing, incoming;
    std::uint64_t seed = 1;
};

struct SimStats {
    std::uint64_t sent = 0, delivered = 0, lost = 0, burst_lost = 0, duplicated = 0, reordered = 0, queue_dropped = 0;
};

class SimulatedLink final : public Link {
public:
    // `clock` gives monotonic nanoseconds (tests pass a virtual clock); the seed makes a run reproducible.
    SimulatedLink(Link& inner, SimProfile outgoing, SimProfile incoming, std::uint64_t seed, std::function<std::int64_t()> clock = {});
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] std::uint64_t passed_over() const noexcept override { return inner_->passed_over(); }
    [[nodiscard]] Address local_address() const override { return inner_->local_address(); }
    [[nodiscard]] bool closed() const noexcept override { return inner_->closed(); }
    [[nodiscard]] std::size_t max_datagram(const Address& peer) const override { return inner_->max_datagram(peer); }
    RelayQuality quality(const Address& peer) const override { return inner_->quality(peer); }
    bool relay() const noexcept override { return inner_->relay(); }
    [[nodiscard]] bool direct(const Address& peer) const noexcept override { return inner_->direct(peer); }
    void joined(const Address& peer) override { inner_->joined(peer); }
    void disconnected(const Address& peer) override { inner_->disconnected(peer); }
    [[nodiscard]] Address source(const Address& peer) const override { return inner_->source(peer); }
    [[nodiscard]] Address remote(const Address& peer) const override { return inner_->remote(peer); }
    [[nodiscard]] platform::SendFailure send_failure() const override { std::lock_guard lock(mutex_); return inner_->send_failure(); }
    void set_profiles(const SimProfile& outgoing, const SimProfile& incoming);  // the editor changes them while playing
    [[nodiscard]] SimPath path() const;  // the profiles as they are now
    void set_inner(Link& inner) { std::lock_guard lock(mutex_); inner_ = &inner; }
    void flush();  // hands every due outgoing datagram to the inner link and starts the delay of what arrived; send and receive call it
    void drain_outgoing();  // hands every held outgoing datagram to the inner link at once (on link replacement or destroy)
    [[nodiscard]] SimStats outgoing_stats() const;
    [[nodiscard]] SimStats incoming_stats() const;

private:
    struct Held {
        std::int64_t due = 0;
        std::uint64_t order = 0;
        Address peer;
        std::vector<std::uint8_t> bytes;
    };
    struct Direction {
        SimProfile profile;
        core::Rng rng;
        std::vector<Held> heap;  // min-heap on (due, order)
        std::int64_t link_free = 0, last_due = 0;
        std::uint64_t queued_bytes = 0;
        bool bad = false;
        SimStats stats;
    };
    void admit(Direction& d, const Address& peer, std::span<const std::uint8_t> bytes, std::int64_t now);
    bool pop_due(Direction& d, std::int64_t now, Held& out);
    [[nodiscard]] std::int64_t now() const { return clock_ ? clock_() : default_now(); }
    [[nodiscard]] static std::int64_t default_now();

    Link* inner_;
    Direction out_, in_;
    std::function<std::int64_t()> clock_;
    std::uint64_t order_ = 0;
    std::uint64_t seed_ = 0;
    mutable std::mutex mutex_;
    std::vector<std::uint8_t> scratch_;
};

// A deterministic run on virtual time: a loopback host echoing, clients behind the simulator sending events, snapshots and bulk.
struct SimulationRun {
    SimProfile profile;
    std::uint32_t clients = 2;
    double seconds = 10;           // sending time; the run then drains until every reliable message arrived
    bool steam = false;
    double drain_seconds = 60;
    std::uint32_t rate = 30;          // events and snapshots per second per client; bulk messages a tenth of it
    std::uint32_t max_bytes = 1500;   // snapshot sizes cycle up to this, events up to 600, bulk up to four times this
    std::uint32_t bandwidth_kbps = 0;
    std::uint64_t seed = 1;
};

struct ChannelReport {
    std::uint64_t sent = 0, delivered = 0, duplicates = 0, out_of_order = 0, corrupt = 0;
    bool ok = false;  // reliable: all arrived once (ordered: in order); unreliable: none twice, none older than one already delivered
};

struct SimulationReport {
    bool ok = false, connected = false;
    std::array<ChannelReport, 3> up{}, down{};  // channel 0 reliable ordered, 1 unreliable sequenced, 2 reliable unordered
    double rtt_ms = 0, packet_loss = 0, seconds = 0;
    std::uint64_t packets_sent = 0, packets_lost = 0, messages_resent = 0, congestion_events = 0;
    SimStats link;
};

[[nodiscard]] SimulationReport run_simulation(const SimulationRun& run);

}  // namespace jage::net

JAGE_FP_STRICT_END
