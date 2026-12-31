#include "jage/net/link.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/net/crypto.hpp"
#include "packet.hpp"
#include "wire.hpp"

namespace jage::net {
namespace {
constexpr std::size_t kRelayQueue = 4096;
}  // namespace

Address Address::ipv4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d, std::uint16_t port) noexcept {
    Address r;
    r.kind = Kind::IPv4;
    r.bytes[0] = a;
    r.bytes[1] = b;
    r.bytes[2] = c;
    r.bytes[3] = d;
    r.port = port;
    return r;
}

Address Address::local(std::uint64_t id, std::uint16_t port) noexcept {
    Address r;
    r.kind = Kind::Local;
    for (int i = 0; i < 8; ++i) r.bytes[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(id >> (8 * i));
    r.port = port;
    return r;
}

std::uint64_t Address::local_id() const noexcept {
    std::uint64_t id = 0;
    for (int i = 0; i < 8; ++i) id |= std::uint64_t{bytes[static_cast<std::size_t>(i)]} << (8 * i);
    return id;
}

Address Address::from(const platform::SocketAddress& a) noexcept {
    Address r;
    r.kind = a.v6 ? Kind::IPv6 : Kind::IPv4;
    r.bytes = a.ip;
    if (!a.v6) std::memset(r.bytes.data() + 4, 0, 12);
    r.port = a.port;
    return r;
}

bool Address::to(platform::SocketAddress& out) const noexcept {
    if (kind != Kind::IPv4 && kind != Kind::IPv6) return false;
    out.ip = bytes;
    out.port = port;
    out.v6 = kind == Kind::IPv6;
    return true;
}

std::uint64_t Address::hash() const noexcept {
    // seeded per process: peers choose their addresses, so a fixed hash would let them flood one bucket
    static const std::array<std::uint8_t, 8> seed = [] {
        std::array<std::uint8_t, 8> s{};
        random_bytes(s);
        return s;
    }();
    std::uint8_t raw[27];
    std::memcpy(raw, seed.data(), 8);
    raw[8] = static_cast<std::uint8_t>(kind);
    std::memcpy(raw + 9, bytes.data(), 16);
    raw[25] = static_cast<std::uint8_t>(port);
    raw[26] = static_cast<std::uint8_t>(port >> 8);
    return core::fnv1a64(std::string_view(reinterpret_cast<const char*>(raw), sizeof raw));
}

namespace {
bool parse_u64(std::string_view s, std::uint64_t& v) {
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return !s.empty() && ec == std::errc() && p == s.data() + s.size();
}
}  // namespace

bool parse_address(std::string_view text, Address& out) {
    std::uint64_t id = 0, port = 0;
    if (text.starts_with("local:")) {
        const std::string_view rest = text.substr(6);
        const std::size_t colon = rest.find(':');
        if (!parse_u64(rest.substr(0, colon), id)) return false;
        if (colon != std::string_view::npos && (!parse_u64(rest.substr(colon + 1), port) || port > 65535)) return false;
        out = Address::local(id, static_cast<std::uint16_t>(port));
        return true;
    }
    std::string_view host;
    bool v6 = false;
    if (text.starts_with("[")) {
        const std::size_t close = text.find(']');
        if (close == std::string_view::npos || close + 1 >= text.size() || text[close + 1] != ':') return false;
        host = text.substr(1, close - 1);
        if (!parse_u64(text.substr(close + 2), port)) return false;
        v6 = true;
    } else {
        const std::size_t colon = text.rfind(':');
        if (colon == std::string_view::npos || !parse_u64(text.substr(colon + 1), port)) return false;
        host = text.substr(0, colon);
    }
    if (port > 65535 || host.empty()) return false;
    platform::SocketAddress a;
    if (!platform::resolve_address(host, static_cast<std::uint16_t>(port), a, v6)) return false;
    out = Address::from(a);
    return true;
}

std::string to_string(const Address& a) {
    switch (a.kind) {
        case Address::Kind::IPv4:
        case Address::Kind::IPv6: {
            platform::SocketAddress s;
            (void)a.to(s);
            return platform::format_address(s);
        }
        case Address::Kind::Local: return "local:" + std::to_string(a.local_id()) + (a.port != 0 ? ":" + std::to_string(a.port) : std::string());
        case Address::Kind::None: break;
    }
    return "none";
}

bool UdpLink::open(const Address& bind, std::size_t buffer_bytes) {
    buffer_bytes_ = buffer_bytes;
    if (!bind.to(bind_) || !socket_.open(bind_, buffer_bytes)) return false;
    bound();
    return true;
}

void UdpLink::bound() {
    const std::lock_guard lock(at_mutex_);
    at_ = Address::from(socket_.local_address());
}

Address UdpLink::local_address() const {
    const std::lock_guard lock(at_mutex_);
    return at_;
}

void UdpLink::reopen(bool same_port) {
    if (!socket_.open() || (!same_port && bind_.port != 0)) return;
    platform::SocketAddress bind = bind_;
    if (same_port) {
        bind.port = socket_.local_address().port;
        socket_ = platform::UdpSocket{};  // the port is free once its socket is closed
    }
    platform::UdpSocket fresh;
    if (fresh.open(bind, buffer_bytes_)) {
        socket_ = std::move(fresh);
        bound();
    } else if (same_port) core::emit(core::Severity::Error, "net", "the UDP port " + std::to_string(bind.port) + " did not open again after the suspension: its clients are lost");
}

bool UdpLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    platform::SocketAddress s;
    return to.to(s) && socket_.send_to(s, datagram);
}

std::ptrdiff_t UdpLink::receive(Address& from, std::span<std::uint8_t> out) {
    platform::SocketAddress s;
    const std::ptrdiff_t n = socket_.recv_from(s, out);
    if (n > 0) from = Address::from(s);
    return n;
}

LoopbackHub::Stats LoopbackHub::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

LoopbackLink::LoopbackLink(LoopbackHub& hub, std::uint64_t id) : hub_(hub), id_(id) {
    std::lock_guard lock(hub_.mutex_);
    hub_.queues_[id_];
}

LoopbackLink::~LoopbackLink() {
    std::lock_guard lock(hub_.mutex_);
    hub_.queues_.erase(id_);
}

void LoopbackLink::rebind(std::uint64_t id) {
    std::lock_guard lock(hub_.mutex_);
    auto node = hub_.queues_.extract(id_);
    id_ = id;
    if (!node.empty()) {
        node.key() = id_;
        hub_.queues_.insert(std::move(node));
    } else {
        hub_.queues_[id_];
    }
}

void LoopbackLink::refuse(platform::SendFailureKind kind, std::string text) {
    if (failure_.kind != kind || failure_.text != text) failure_.count = 0;
    failure_.kind = kind;
    failure_.text = std::move(text);
    ++failure_.count;
}

platform::SendFailure LoopbackLink::send_failure() const {
    std::lock_guard lock(hub_.mutex_);
    return failure_;
}

bool LoopbackLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    std::lock_guard lock(hub_.mutex_);
    if (to.kind != Address::Kind::Local) {
        refuse(platform::SendFailureKind::Other, "a loopback link sends to local addresses only, not to " + to_string(to));
        return false;
    }
    if (datagram.size() > kMaxDatagram) {
        refuse(platform::SendFailureKind::TooLarge, "a datagram of " + std::to_string(datagram.size()) + " bytes is larger than " + std::to_string(kMaxDatagram));
        return false;
    }
    const auto it = hub_.queues_.find(to.local_id());
    if (it == hub_.queues_.end()) {
        ++hub_.stats_.dropped;
        refuse(platform::SendFailureKind::Unreachable, "no loopback link has the address " + to_string(to));
        return false;
    }
    if (it->second.size() >= hub_.queue_limit_) {
        ++hub_.stats_.dropped;
        return true;
    }
    std::vector<std::uint8_t> bytes;
    if (!hub_.spare_.empty()) {
        bytes = std::move(hub_.spare_.back());
        hub_.spare_.pop_back();
    }
    bytes.assign(datagram.begin(), datagram.end());
    it->second.push_back({Address::local(id_), std::move(bytes)});
    return true;
}

std::ptrdiff_t LoopbackLink::receive(Address& from, std::span<std::uint8_t> out) {
    std::lock_guard lock(hub_.mutex_);
    auto& q = hub_.queues_[id_];
    while (!q.empty()) {
        LoopbackHub::Datagram d = std::move(q.front());
        q.pop_front();
        const std::size_t n = d.bytes.size();
        const bool fits = n <= out.size();
        if (fits) {
            std::copy_n(d.bytes.begin(), n, out.begin());
            from = d.from;
            ++hub_.stats_.delivered;
        }
        if (hub_.spare_.size() < 256) hub_.spare_.push_back(std::move(d.bytes));
        if (fits) return static_cast<std::ptrdiff_t>(n);
    }
    return 0;
}

namespace {
using RouteCounters = std::array<std::string, 3>;
const RouteCounters& route_counters(std::size_t index) {
    // The profiler keeps string views past the lifetime of a connection.
    static std::mutex mutex;
    static std::deque<RouteCounters> names;
    std::lock_guard lock(mutex);
    while (names.size() <= index) {
        const auto prefix = "net.relay." + std::to_string(names.size()) + ".";
        names.push_back({prefix + "ping_ms", prefix + "loss_ppm", prefix + "pop"});
    }
    return names[index];
}
}  // namespace

struct RelayLink::Route {
    RelayQuality sample;
    const RouteCounters* counters = nullptr;
    std::size_t index = 0;
    Address remote;
    Key key{};
    ReplayWindow window;
    std::uint64_t sequence = 0;
    bool enabled = false;
};

RelayLink::RelayLink(std::uint64_t id) : local_(address(id)) {}
RelayLink::~RelayLink() = default;

void RelayLink::set_exchange(const RelayExchange& exchange) {
    const std::lock_guard lock(mutex_);
    exchange_ = exchange;
}

bool RelayLink::any_thread() const noexcept {
    const std::lock_guard lock(mutex_);
    return exchange_.valid();
}

bool RelayLink::admitted(std::uint64_t id) const {
    const std::lock_guard lock(mutex_);
    return peers_.contains(id);
}

void RelayLink::exchange() {
    const std::lock_guard lock(mutex_);
    if (!exchange_.valid()) return;
    std::array<std::uint8_t, kMaxDatagram> bytes{};
    std::uint64_t id = 0;
    while (std::uint32_t n = get(out_, id, bytes)) exchange_.send(exchange_.context, id, bytes.data(), n);
    for (std::size_t k = 0; k < kRelayQueue && in_.size() < kRelayQueue; ++k) {
        const std::uint32_t n = exchange_.receive(exchange_.context, &id, bytes.data(), static_cast<std::uint32_t>(bytes.size()));
        if (n == 0) break;
        if (n <= bytes.size()) (void)feed(id, std::span<const std::uint8_t>(bytes).first(n));
    }
}

std::uint16_t RelayLink::open_udp(const Address& endpoint, bool host) {
    const std::lock_guard lock(mutex_);
    if (udp_ || (!host && !endpoint.port)) return 0;
    Address bind = endpoint;
    if (!host) bind = Address{endpoint.kind};
    auto udp = std::make_unique<UdpLink>();
    if (!udp->open(bind)) return 0;
    if (!host) target_ = endpoint;
    udp_ = std::move(udp);
    return udp_->local_address().port;
}

bool RelayLink::admit(std::uint64_t id, std::span<const std::uint8_t> grant) {
    const std::lock_guard lock(mutex_);
    if (!id || id == local_.local_id() || peers_.size() >= 65535 || peers_.contains(id)) return false;
    auto route = std::make_unique<Route>();
    route->index = free_indices_.empty() ? peers_.size() : free_indices_.back();
    if (!free_indices_.empty()) free_indices_.pop_back();
    route->counters = &route_counters(route->index);
    if (grant.size() == kConnectTokenBytes) {
        constexpr std::uint8_t label[] = "jage/direct-udp/1";
        route->key = hmac_sha256(grant, label);
        route->enabled = true;
    }
    peers_.emplace(id, std::move(route));
    return true;
}

void RelayLink::revoke(std::uint64_t id) {
    const std::lock_guard lock(mutex_);
    if (const auto it = peers_.find(id); it != peers_.end()) {
        free_indices_.push_back(it->second->index);
        peers_.erase(it);
    }
    const auto match = [id](const Packet& p) { return p.id == id; };
    std::erase_if(in_, match);
    std::erase_if(out_, match);
}

platform::SendFailure RelayLink::send_failure() const {
    const std::lock_guard lock(mutex_);
    return udp_ ? udp_->send_failure() : platform::SendFailure{};
}

bool RelayLink::direct(const Address& peer) const noexcept {
    const std::lock_guard lock(mutex_);
    const auto it = peers_.find(peer.local_id());
    return it != peers_.end() && it->second->enabled && it->second->remote.valid();
}

RelayQuality RelayLink::quality(const Address& peer) const {
    const std::lock_guard lock(mutex_);
    const auto it = peers_.find(peer.local_id());
    return it == peers_.end() || direct(peer) ? RelayQuality{} : it->second->sample;
}

bool RelayLink::measure(std::uint64_t id, RelayQuality sample) {
    const std::lock_guard lock(mutex_);
    const auto it = peers_.find(id);
    if (it == peers_.end() || sample.ping_ms < -1 || sample.loss_ppm < -1 || sample.loss_ppm > 1000000) return false;
    auto& route = *it->second;
    route.sample = sample;
    const auto q = quality(address(id));
    core::counter((*route.counters)[0], "net", q.ping_ms);
    core::counter((*route.counters)[1], "net", q.loss_ppm);
    core::counter((*route.counters)[2], "net", q.pop);
    return true;
}

bool RelayLink::put(Queue& q, std::uint64_t id, std::span<const std::uint8_t> bytes) {
    if (q.size() >= kRelayQueue || bytes.empty() || bytes.size() > kMaxDatagram || !peers_.contains(id)) return false;
    q.push_back({id, {bytes.begin(), bytes.end()}});
    return true;
}

std::uint32_t RelayLink::get(Queue& q, std::uint64_t& id, std::span<std::uint8_t> out) {
    if (q.empty() || q.front().data.size() > out.size()) return 0;
    id = q.front().id;
    const auto n = static_cast<std::uint32_t>(q.front().data.size());
    std::copy_n(q.front().data.data(), n, out.data());
    q.pop_front();
    return n;
}

bool RelayLink::feed(std::uint64_t id, std::span<const std::uint8_t> bytes) {
    const std::lock_guard lock(mutex_);
    if (!put(in_, id, bytes)) return false;
    peers_.at(id)->enabled = false;
    return true;
}
std::uint32_t RelayLink::take(std::uint64_t& id, std::span<std::uint8_t> out) {
    const std::lock_guard lock(mutex_);
    return get(out_, id, out);
}

bool RelayLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    const std::lock_guard lock(mutex_);
    const auto id = to.local_id();
    const auto it = peers_.find(id);
    if (!is_address(to) || it == peers_.end() || datagram.empty() || datagram.size() > kMinDatagram) return false;
    auto& route = *it->second;
    const Address remote = route.remote.valid() ? route.remote : target_;
    if (udp_ && route.enabled && remote.valid()) {
        // The first six requests try UDP. Only an authenticated reply pins the path.
        if (route.remote.valid() || route.sequence < 6) {
            std::array<std::uint8_t, kMaxDatagram> frame{};
            wire::Writer w(frame);
            w.u64(local_.local_id());
            w.u64(route.sequence++);
            w.bytes(datagram);
            w.bytes(hmac_sha256(route.key, std::span(frame).first(w.size())));
            if (udp_->send(remote, std::span(frame).first(w.size()))) return true;
        }
        route.enabled = false;
    }
    return put(out_, id, datagram);
}

std::ptrdiff_t RelayLink::receive_udp(Address& from, std::span<std::uint8_t> out) {
    std::array<std::uint8_t, kMaxDatagram> frame{};
    constexpr std::size_t overhead = 16 + sizeof(Mac);
    for (int attempt = 0; attempt < 32; ++attempt, ++passed_over_) {
        Address remote;
        const auto n = udp_->receive(remote, frame);
        if (n == platform::kPassedOver) return n;
        if (n <= 0) return 0;
        const auto size = static_cast<std::size_t>(n);
        if (size <= overhead || size > overhead + std::min(kMinDatagram, out.size())) continue;
        const auto packet = std::span(frame).first(size);
        wire::Reader r(packet);
        std::uint64_t id = 0, sequence = 0;
        if (!r.u64(id) || !r.u64(sequence)) continue;
        const auto it = peers_.find(id);
        if (it == peers_.end() || !it->second->enabled) continue;
        auto& route = *it->second;
        if ((target_.valid() && remote != target_) || (route.remote.valid() && remote != route.remote)) continue;
        if (route.window.seen(sequence) ||
            !constant_time_equal(packet.last(sizeof(Mac)), hmac_sha256(route.key, packet.first(size - sizeof(Mac))))) continue;
        route.window.mark(sequence);
        route.remote = remote;
        from = address(id);
        std::copy_n(frame.data() + 16, size - overhead, out.data());
        return static_cast<std::ptrdiff_t>(size - overhead);
    }
    return platform::kPassedOver;
}

std::uint64_t RelayLink::passed_over() const noexcept {
    const std::lock_guard lock(mutex_);
    return passed_over_ + (udp_ ? udp_->passed_over() : 0);
}

std::ptrdiff_t RelayLink::receive(Address& from, std::span<std::uint8_t> out) {
    const std::lock_guard lock(mutex_);
    if (udp_ && in_.empty()) return receive_udp(from, out);
    std::uint64_t id = 0;
    const auto n = get(in_, id, out);
    if (n != 0) from = address(id);
    return static_cast<std::ptrdiff_t>(n);
}

}  // namespace jage::net
