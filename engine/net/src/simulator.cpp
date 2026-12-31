#include "jage/net/simulator.hpp"

#include <algorithm>
#include <array>

#include "jage/platform/time.hpp"

namespace jage::net {
namespace {

struct Named {
    std::string_view name;
    SimProfile profile;
};

SimProfile make(double latency, double jitter, double loss, double burst, double burst_length, double dup, double reorder, double reorder_ms, double kbps, std::uint32_t queue) {
    SimProfile p;
    p.latency_ms = latency;
    p.jitter_ms = jitter;
    p.loss = loss;
    p.burst_loss = burst;
    p.burst_length = burst_length;
    p.duplicate = dup;
    p.reorder = reorder;
    p.reorder_ms = reorder_ms;
    p.bandwidth_kbps = kbps;
    p.queue_bytes = queue;
    return p;
}

const std::array<Named, 7>& profiles() {
    static const std::array<Named, 7> table = {{
        {"none", SimProfile{}},
        {"lan", make(0.5, 0.2, 0, 0, 4, 0, 0, 0, 0, 64 * 1024)},
        {"wifi", make(3, 4, 0.005, 0.002, 3, 0, 0, 0, 0, 64 * 1024)},
        {"d21", make(50, 0, 0.02, 0, 4, 0, 0, 0, 0, 64 * 1024)},
        {"mobile", make(40, 20, 0.01, 0.005, 4, 0.005, 0.01, 30, 8000, 64 * 1024)},
        {"congested", make(30, 2, 0.005, 0, 4, 0, 0, 0, 1000, 32 * 1024)},
        {"hostile", make(80, 40, 0.10, 0.02, 5, 0.05, 0.10, 40, 2000, 48 * 1024)},
    }};
    return table;
}

constexpr std::int64_t ms(double v) { return static_cast<std::int64_t>(v * 1e6); }

bool later(const auto& a, const auto& b) { return a.due != b.due ? a.due > b.due : a.order > b.order; }

}  // namespace

bool sim_profile(std::string_view name, SimProfile& out) {
    for (const Named& n : profiles())
        if (n.name == name) {
            out = n.profile;
            return true;
        }
    return false;
}

std::span<const std::string_view> sim_profile_names() noexcept {
    static const std::array<std::string_view, 7> names = {"none", "lan", "wifi", "d21", "mobile", "congested", "hostile"};
    return names;
}

std::int64_t SimulatedLink::default_now() { return platform::monotonic_ns(); }

SimulatedLink::SimulatedLink(Link& inner, SimProfile outgoing, SimProfile incoming, std::uint64_t seed, std::function<std::int64_t()> clock)
    : inner_(&inner), clock_(std::move(clock)) {
    out_.profile = outgoing;
    in_.profile = incoming;
    out_.rng = core::Rng::stream(seed, "net.sim", 0);
    in_.rng = core::Rng::stream(seed, "net.sim", 1);
    seed_ = seed;
    scratch_.resize(1500);
}

void SimulatedLink::set_profiles(const SimProfile& outgoing, const SimProfile& incoming) {
    std::lock_guard lock(mutex_);
    out_.profile = outgoing;
    in_.profile = incoming;
}

SimPath SimulatedLink::path() const {
    std::lock_guard lock(mutex_);
    return {out_.profile, in_.profile, seed_};
}

void SimulatedLink::admit(Direction& d, const Address& peer, std::span<const std::uint8_t> bytes, std::int64_t now) {
    const SimProfile& p = d.profile;
    ++d.stats.sent;
    if (d.bad) {
        if (d.rng.chance(1.0 / std::max(p.burst_length, 1.0))) d.bad = false;
        ++d.stats.burst_lost;
        ++d.stats.lost;
        return;
    }
    if (p.burst_loss > 0 && d.rng.chance(p.burst_loss)) {
        d.bad = true;
        ++d.stats.burst_lost;
        ++d.stats.lost;
        return;
    }
    if (p.loss > 0 && d.rng.chance(p.loss)) {
        ++d.stats.lost;
        return;
    }
    const int copies = p.duplicate > 0 && d.rng.chance(p.duplicate) ? 2 : 1;
    if (copies == 2) ++d.stats.duplicated;
    for (int k = 0; k < copies; ++k) {
        std::int64_t depart = now;
        if (p.bandwidth_kbps > 0) {
            d.link_free = std::max(d.link_free, now);
            const double backlog = static_cast<double>(d.link_free - now) * p.bandwidth_kbps / 8e6;
            if (backlog + static_cast<double>(bytes.size()) > p.queue_bytes) {
                ++d.stats.queue_dropped;
                continue;
            }
            d.link_free += static_cast<std::int64_t>(static_cast<double>(bytes.size()) * 8e6 / p.bandwidth_kbps);
            depart = d.link_free;
        }
        std::int64_t due = depart + ms(p.latency_ms) + (p.jitter_ms > 0 ? ms(d.rng.uniform(0, p.jitter_ms)) : 0);
        due = std::max(due, d.last_due);
        d.last_due = due;
        if (p.reorder > 0 && d.rng.chance(p.reorder)) {
            due += ms(p.reorder_ms);
            ++d.stats.reordered;
        }
        if (d.heap.size() >= 65536) {
            ++d.stats.queue_dropped;
            continue;
        }
        Held h;
        h.due = due;
        h.order = order_++;
        h.peer = peer;
        h.bytes.assign(bytes.begin(), bytes.end());
        d.heap.push_back(std::move(h));
        std::push_heap(d.heap.begin(), d.heap.end(), [](const Held& a, const Held& b) { return later(a, b); });
    }
}

bool SimulatedLink::pop_due(Direction& d, std::int64_t now, Held& out) {
    if (d.heap.empty() || d.heap.front().due > now) return false;
    std::pop_heap(d.heap.begin(), d.heap.end(), [](const Held& a, const Held& b) { return later(a, b); });
    out = std::move(d.heap.back());
    d.heap.pop_back();
    return true;
}

void SimulatedLink::drain_outgoing() {
    std::lock_guard lock(mutex_);
    while (!out_.heap.empty()) {
        std::pop_heap(out_.heap.begin(), out_.heap.end(), [](const Held& a, const Held& b) { return later(a, b); });
        Held h = std::move(out_.heap.back());
        out_.heap.pop_back();
        ++out_.stats.delivered;
        (void)inner_->send(h.peer, h.bytes);
    }
}

void SimulatedLink::flush() {
    std::lock_guard lock(mutex_);
    const std::int64_t t = now();
    Held h;
    while (pop_due(out_, t, h)) {
        ++out_.stats.delivered;
        (void)inner_->send(h.peer, h.bytes);
    }
    // what reached the inner link starts its delay now, not at the next receive
    for (;;) {
        Address peer;
        const std::ptrdiff_t n = inner_->receive(peer, scratch_);
        if (n <= 0) break;
        admit(in_, peer, std::span<const std::uint8_t>(scratch_.data(), static_cast<std::size_t>(n)), t);
    }
}

bool SimulatedLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    {
        std::lock_guard lock(mutex_);
        admit(out_, to, datagram, now());
    }
    flush();
    return true;
}

std::ptrdiff_t SimulatedLink::receive(Address& from, std::span<std::uint8_t> out) {
    flush();
    std::lock_guard lock(mutex_);
    const std::int64_t t = now();
    for (;;) {
        Address peer;
        const std::ptrdiff_t n = inner_->receive(peer, scratch_);
        if (n == platform::kPassedOver) continue;
        if (n < 0) return n;
        if (n == 0) break;
        admit(in_, peer, std::span<const std::uint8_t>(scratch_.data(), static_cast<std::size_t>(n)), t);
    }
    Held h;
    while (pop_due(in_, t, h)) {
        if (h.bytes.size() > out.size()) continue;
        std::copy(h.bytes.begin(), h.bytes.end(), out.begin());
        from = h.peer;
        ++in_.stats.delivered;
        return static_cast<std::ptrdiff_t>(h.bytes.size());
    }
    return 0;
}

SimStats SimulatedLink::outgoing_stats() const {
    std::lock_guard lock(mutex_);
    return out_.stats;
}

SimStats SimulatedLink::incoming_stats() const {
    std::lock_guard lock(mutex_);
    return in_.stats;
}

}  // namespace jage::net
