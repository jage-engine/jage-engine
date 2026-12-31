#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/net/host.hpp"
#include "jage/platform/time.hpp"
#include "cpace.hpp"
#include "lan.hpp"
#include "third_party.hpp"
#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::array<std::uint8_t, 8> kMagic = {'J', 'A', 'G', 'E', '-', 'L', 'A', 'N'};
// join: Hello (sid, Ya) -> Share (sid, Yb) -> Proof (sid, client confirmation, address) -> Grant (sid, host confirmation, sealed token) or Refused
enum class LanKind : std::uint8_t { Query = 1, Beacon = 2, Hello = 3, Grant = 4, Refused = 5, Share = 6, Proof = 7 };
constexpr std::size_t kQueryBytes = 128;
constexpr std::size_t kPaddedBytes = lan_detail::kPaddedBytes;
constexpr std::size_t kHeaderBytes = 8 + 1 + 8;
constexpr std::size_t kMaxName = lan_detail::kMaxName;
constexpr std::size_t kMaxExchanges = 64;
constexpr std::int64_t kExchangeLife = 10'000'000'000;
constexpr std::int64_t kStall = 250'000'000;  // a longer gap between two updates is the host's own standstill

std::uint64_t unix_now() { return static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000); }

void header(wire::Writer& w, LanKind kind, std::uint64_t protocol_id) {
    w.bytes(kMagic);
    w.u8(static_cast<std::uint8_t>(kind));
    w.u64(protocol_id);
}

bool read_header(wire::Reader& r, LanKind& kind, std::uint64_t& protocol_id) {
    std::span<const std::uint8_t> magic;
    std::uint8_t k = 0;
    if (!r.bytes(magic, 8) || std::memcmp(magic.data(), kMagic.data(), 8) != 0 || !r.u8(k) || !r.u64(protocol_id)) return false;
    kind = static_cast<LanKind>(k);
    return true;
}

std::span<const std::uint8_t> text(std::string_view t) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(t.data()), t.size()); }

std::string code_text(std::uint32_t code) {
    char t[8];
    std::snprintf(t, sizeof t, "%06u", code);
    return t;
}

// CPace's channel identifier: the protocol, the build's protocol id and the host's random id
std::vector<std::uint8_t> channel_id(std::uint64_t protocol_id, const std::array<std::uint8_t, 32>& host_id) {
    const std::span<const std::uint8_t> label = text("jage-lan");
    std::vector<std::uint8_t> ci(label.begin(), label.end());
    for (int i = 0; i < 8; ++i) ci.push_back(static_cast<std::uint8_t>(protocol_id >> (8 * i)));
    ci.insert(ci.end(), host_id.begin(), host_id.end());
    return ci;
}

// keys from the ISK: the client's and the host's confirmation, the key that seals the token
Mac derive(const cpace::Isk& isk, std::string_view label, const cpace::Point& ya, const cpace::Point& yb) {
    const std::span<const std::uint8_t> l = text(label);
    std::vector<std::uint8_t> m(l.begin(), l.end());
    m.insert(m.end(), ya.begin(), ya.end());
    m.insert(m.end(), yb.begin(), yb.end());
    return hmac_sha256(isk, m);
}

std::array<std::uint8_t, kHeaderBytes> ad_of(LanKind kind, std::uint64_t protocol_id) {
    std::array<std::uint8_t, kHeaderBytes> ad{};
    wire::Writer w(ad);
    header(w, kind, protocol_id);
    return ad;
}

}  // namespace

namespace lan_detail {

bool parse_beacon(std::span<const std::uint8_t> datagram, std::uint64_t protocol_id, LanGame& g, std::uint16_t& port) {
    wire::Reader r(datagram);
    LanKind kind{};
    std::uint64_t pid = 0;
    std::uint8_t name_len = 0;
    std::span<const std::uint8_t> name;
    if (!read_header(r, kind, pid) || kind != LanKind::Beacon || pid != protocol_id || !r.u16(port) || !r.u16(g.players) || !r.u16(g.max_players) ||
        !r.copy(g.host_id) || !r.u8(name_len) || name_len > kMaxName || !r.bytes(name, name_len))
        return false;
    g.name.assign(reinterpret_cast<const char*>(name.data()), name.size());
    return true;
}

bool start_join(JoinState& j, const LanGame& game, std::uint64_t protocol_id, std::uint32_t join_code) {
    j.protocol_id = protocol_id;
    j.game = game;
    random_bytes(j.sid);
    const std::vector<std::uint8_t> ci = channel_id(protocol_id, game.host_id);
    if (!cpace::start(code_text(join_code), ci, j.sid, j.self)) return false;
    j.message.fill(0);
    wire::Writer w(j.message);
    header(w, LanKind::Hello, protocol_id);
    w.bytes(j.sid);
    w.bytes(j.self.Y);
    return true;
}

JoinReply join_reply(JoinState& j, std::span<const std::uint8_t> datagram, std::array<std::uint8_t, kConnectTokenBytes>& token) {
    wire::Reader r(datagram);
    LanKind kind{};
    std::uint64_t pid = 0;
    cpace::Sid their{};
    if (!read_header(r, kind, pid) || pid != j.protocol_id || !r.copy(their) || their != j.sid) return JoinReply::Ignored;
    if (kind == LanKind::Refused) return JoinReply::Refused;
    if (kind == LanKind::Share && !j.shared) {
        if (!r.copy(j.yb) || !cpace::finish(j.self, j.yb, j.sid, j.self.Y, {}, j.yb, {}, j.isk)) return JoinReply::Denied;
        j.shared = true;
        // the client proves the code first, so a host that guesses gets one guess per join and never the token key
        j.message.fill(0);
        wire::Writer w(j.message);
        header(w, LanKind::Proof, j.protocol_id);
        w.bytes(j.sid);
        w.bytes(derive(j.isk, "jage-lan client", j.self.Y, j.yb));
        std::array<std::uint8_t, kAddressBytes> address{};
        write_address(address.data(), j.game.address);
        const auto ad = ad_of(LanKind::Proof, j.protocol_id);
        aead_seal(derive(j.isk, "jage-lan seal", j.self.Y, j.yb), nonce_from_sequence(0), ad, address, std::span<std::uint8_t>(j.message.data() + w.size(), kAddressBytes + kTagBytes));
        return JoinReply::Proof;
    }
    std::span<const std::uint8_t> confirmation, sealed;
    Nonce nonce{};
    if (kind != LanKind::Grant || !j.shared || !r.bytes(confirmation, 32) || !r.copy(nonce) || !r.bytes(sealed, kConnectTokenBytes + kTagBytes)) return JoinReply::Ignored;
    if (!constant_time_equal(derive(j.isk, "jage-lan host", j.self.Y, j.yb), confirmation)) return JoinReply::Denied;  // the host does not know the code
    const auto gad = ad_of(LanKind::Grant, j.protocol_id);
    return aead_open(derive(j.isk, "jage-lan seal", j.self.Y, j.yb), nonce, gad, sealed, token) ? JoinReply::Granted : JoinReply::Denied;
}

}  // namespace lan_detail

LoopbackHost::LoopbackHost(Config config, std::uint32_t max_clients) : config_(std::move(config)), link_(hub_, kServerId) {
    random_bytes(key_);
    ServerConfig sc;
    sc.transport = config_;
    sc.token_keys = {{0, key_}};
    sc.public_addresses = {address()};
    sc.max_clients = max_clients;
    sc.connects_per_second = 1000;
    server_ = std::make_unique<Server>(std::move(sc));
    server_->add_link(link_);
}

std::array<std::uint8_t, kConnectTokenBytes> LoopbackHost::token(std::uint64_t client_id, std::span<const std::uint8_t> user_data) const {
    std::array<std::uint8_t, kConnectTokenBytes> t{};
    const Address server = address();
    TokenRequest r;
    r.protocol_id = config_.protocol_id;
    r.client_id = client_id;
    r.now_unix = unix_now();
    r.expire_seconds = 60;
    r.servers = std::span<const Address>(&server, 1);
    std::copy_n(user_data.begin(), std::min(user_data.size(), r.user_data.size()), r.user_data.begin());  // memcpy would get null for no user data
    (void)issue_connect_token(key_, r, t);
    return t;
}

bool LanHost::open(const LanHostConfig& config, Config transport, ServerConfig& settings, std::string& error) {
    config_ = config;
    transport_ = std::move(transport);
    transport_.any_thread = true;  // a beacon of the thread beside counts the server's players
    platform::SocketAddress d;
    if (!config.bind.to(d) || !game_.open(config.bind)) {
        error = "cannot bind UDP " + to_string(config.bind);
        return false;
    }
    d.port = config.discovery_port;
    if (!discovery_.open(d)) {
        error = "cannot bind the discovery port " + std::to_string(config.discovery_port) + ": another program on this machine has it";
        return false;
    }
    (void)discovery_.set_broadcast(true);
    random_bytes(token_key_);
    random_bytes(host_id_);
    code_ = config.join_code;
    if (code_ == 0) {
        std::array<std::uint8_t, 4> r{};
        random_bytes(r);
        code_ = 100000 + wire::load_le32(r.data()) % 900000;
    }
    settings = {};
    settings.transport = transport_;
    settings.token_keys = {{0, token_key_}};
    settings.check_server_address = false;
    settings.max_clients = config.max_clients;
    settings.away_seconds = config.away_seconds;
    return true;
}

void LanHost::attach(Server& server) {
    server_ = &server;
    server_->add_link(game_);
    owner_real_ = platform::monotonic_ns();
    if (platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, [](void* self) { static_cast<LanHost*>(self)->answer_beside(); }, this, beside_)) return;
    core::emit(core::Severity::Warning, "net", "the LAN host's thread did not start: no search finds the host and no join is answered while its main thread stands");
}

bool LanHost::start(const LanHostConfig& config, Config transport) {
    ServerConfig settings;
    std::string error;
    if (!open(config, std::move(transport), settings, error)) return false;
    own_server_ = std::make_unique<Server>(std::move(settings));
    attach(*own_server_);
    return true;
}

std::array<std::uint8_t, kConnectTokenBytes> LanHost::token(const Address& at) {
    const std::lock_guard lock(mutex_);
    std::array<std::uint8_t, kConnectTokenBytes> t{};
    TokenRequest r;
    r.protocol_id = transport_.protocol_id;
    r.client_id = next_client_++;
    r.now_unix = unix_now();
    r.expire_seconds = 60;
    r.servers = std::span<const Address>(&at, 1);
    (void)issue_connect_token(token_key_, r, t);
    return t;
}

struct LanHost::Exchange {
    cpace::Sid sid{};
    platform::SocketAddress from;
    cpace::Point ya{}, yb{};
    cpace::Isk isk{};
    std::int64_t created = 0;
    bool granted = false;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    ~Exchange() { sodium_memzero(isk.data(), isk.size()); }
};

LanHost::LanHost() = default;
LanHost::~LanHost() { stop_answering(); }

void LanHost::stop_answering() {
    {
        const std::lock_guard lock(mutex_);
        ends_ = true;
    }
    wake_.notify_all();
    if (beside_.joinable) platform::join_thread(beside_);
    discovery_.close();
}

void LanHost::refuse(const platform::SocketAddress& from, std::span<const std::uint8_t> sid) {
    ++refused_;
    const std::int64_t now = platform::monotonic_ns();
    const std::uint32_t shift = std::min<std::uint32_t>(consecutive_refusals_++, 30);
    quiet_until_ = now + std::min(config_.refusal_backoff_max_ns, config_.refusal_backoff_ns << shift);
    if (++wrong_answers_ >= config_.rotate_after) {
        std::array<std::uint8_t, 4> r{};
        random_bytes(r);
        code_ = 100000 + wire::load_le32(r.data()) % 900000;
        wrong_answers_ = 0;
        ++rotations_;
        exchanges_.clear();
        core::emit(core::Severity::Warning, "net", "LAN join code replaced after repeated wrong answers");
    }
    std::array<std::uint8_t, kHeaderBytes + 16> out{};
    wire::Writer w(out);
    header(w, LanKind::Refused, transport_.protocol_id);
    w.bytes(sid);
    (void)discovery_.send_to(from, std::span<const std::uint8_t>(out.data(), w.size()));
}

void LanHost::answer(const platform::SocketAddress& from, std::span<const std::uint8_t> datagram) {
    wire::Reader r(datagram);
    LanKind kind{};
    std::uint64_t protocol_id = 0;
    if (!read_header(r, kind, protocol_id) || protocol_id != transport_.protocol_id) return;
    std::array<std::uint8_t, kPaddedBytes> out{};
    wire::Writer w(out);
    if (kind == LanKind::Query && datagram.size() == kQueryBytes) {
        header(w, LanKind::Beacon, protocol_id);
        w.u16(game_.local_address().port);
        w.u16(static_cast<std::uint16_t>(server_->client_count()));
        w.u16(static_cast<std::uint16_t>(server_->login_limit()));
        w.bytes(host_id_);
        const std::size_t n = std::min(config_.name.size(), kMaxName);
        w.u8(static_cast<std::uint8_t>(n));
        w.bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(config_.name.data()), n));
        (void)discovery_.send_to(from, std::span<const std::uint8_t>(out.data(), w.size()));
        return;
    }
    if ((kind != LanKind::Hello && kind != LanKind::Proof) || datagram.size() != kPaddedBytes) return;
    const std::int64_t now = platform::monotonic_ns();
    if (now < quiet_until_) return;
    cpace::Sid sid{};
    if (!r.copy(sid)) return;
    std::erase_if(exchanges_, [&](const auto& e) { return now - e->created > kExchangeLife; });
    const auto it = std::find_if(exchanges_.begin(), exchanges_.end(), [&](const auto& e) { return e->sid == sid && e->from == from; });
    if (kind == LanKind::Hello) {
        Exchange* x = it != exchanges_.end() ? it->get() : nullptr;
        if (x == nullptr) {
            // a new exchange costs two ristretto255 multiplications: 32 per second in all
            join_tokens_ = std::min(32.0, join_tokens_ + 32.0 * static_cast<double>(now - join_time_) / 1e9);
            join_time_ = now;
            if (join_tokens_ < 1.0) return;
            join_tokens_ -= 1.0;
            auto e = std::make_unique<Exchange>();
            e->sid = sid;
            e->from = from;
            e->created = now;
            if (!r.copy(e->ya)) return;
            cpace::Party host;
            const std::vector<std::uint8_t> ci = channel_id(protocol_id, host_id_);
            if (!cpace::start(code_text(code_.load(std::memory_order_relaxed)), ci, sid, host) || !cpace::finish(host, e->ya, sid, e->ya, {}, host.Y, {}, e->isk)) return;
            e->yb = host.Y;
            if (exchanges_.size() >= kMaxExchanges) exchanges_.erase(exchanges_.begin());
            exchanges_.push_back(std::move(e));
            x = exchanges_.back().get();
        }
        header(w, LanKind::Share, protocol_id);
        w.bytes(sid);
        w.bytes(x->yb);
        (void)discovery_.send_to(from, std::span<const std::uint8_t>(out.data(), w.size()));
        return;
    }
    if (it == exchanges_.end()) return;
    Exchange& x = **it;
    std::span<const std::uint8_t> confirmation, sealed;
    Address desired;
    if (!r.bytes(confirmation, 32) || !r.bytes(sealed, kAddressBytes + kTagBytes)) return;
    const Mac expect = derive(x.isk, "jage-lan client", x.ya, x.yb);
    std::array<std::uint8_t, kAddressBytes> address{};
    const Key seal_key = derive(x.isk, "jage-lan seal", x.ya, x.yb);
    const auto ad = ad_of(LanKind::Proof, protocol_id);
    if (!constant_time_equal(expect, confirmation) || !aead_open(seal_key, nonce_from_sequence(0), ad, sealed, address) || !read_address(address.data(), desired)) {
        exchanges_.erase(it);
        refuse(from, sid);
        return;
    }
    if (!x.granted) {
        TokenRequest t;
        t.protocol_id = protocol_id;
        t.client_id = next_client_++;
        t.now_unix = unix_now();
        t.expire_seconds = 60;
        t.servers = std::span<const Address>(&desired, 1);
        if (!issue_connect_token(token_key_, t, x.token)) return;
        x.granted = true;
        consecutive_refusals_ = 0;
        ++joins_;
    }
    header(w, LanKind::Grant, protocol_id);
    w.bytes(sid);
    w.bytes(derive(x.isk, "jage-lan host", x.ya, x.yb));
    Nonce nonce{};
    random_bytes(nonce);  // a repeated proof gets the same token under a fresh nonce
    w.bytes(nonce);
    const auto gad = ad_of(LanKind::Grant, protocol_id);
    aead_seal(seal_key, nonce, gad, x.token, std::span<std::uint8_t>(out.data() + w.size(), kConnectTokenBytes + kTagBytes));
    (void)discovery_.send_to(from, std::span<const std::uint8_t>(out.data(), w.size() + kConnectTokenBytes + kTagBytes));
}

void LanHost::answer_waiting() {
    std::array<std::uint8_t, 1500> buffer{};
    for (int k = 0; k < 256; ++k) {
        platform::SocketAddress from;
        const std::ptrdiff_t n = discovery_.recv_from(from, buffer);
        if (n == platform::kPassedOver) continue;
        if (n <= 0) break;
        answer(from, std::span<const std::uint8_t>(buffer.data(), static_cast<std::size_t>(n)));
    }
}

void LanHost::update(std::int64_t now_ns) {
    if (server_ == nullptr) return;
    {
        const std::lock_guard lock(mutex_);
        answer_waiting();
        owner_real_ = platform::monotonic_ns();
    }
    server_->update(now_ns);
}

void LanHost::answer_beside() {
    platform::set_current_thread_name("net-lan-host");
    std::unique_lock lock(mutex_);
    while (!wake_.wait_for(lock, std::chrono::milliseconds(100), [&] { return ends_; })) {
        const std::int64_t stood = platform::monotonic_ns() - owner_real_;
        if (stood > kStall && stood <= std::int64_t{kStandSeconds} * 1'000'000'000) answer_waiting();
    }
}

namespace {

constexpr std::int64_t kAskAgainNs = 500'000'000;
constexpr std::int64_t kJoinAgainNs = 250'000'000;
constexpr int kOtherVersions = 32;  // the protocol numbers on each side of this build's that a silent address is asked with
constexpr int kOtherVersionsOften = 4;  // of the first questions all but the first ask with them, of the later ones every fourth

bool stopped(const std::atomic<bool>* stop) noexcept { return stop != nullptr && stop->load(std::memory_order_relaxed); }

void ask(platform::UdpSocket& s, const platform::SocketAddress& to, std::uint64_t protocol_id) {
    std::array<std::uint8_t, kQueryBytes> query{};
    wire::Writer w(query);
    header(w, LanKind::Query, protocol_id);
    (void)s.send_to(to, query);
}

bool same_machine(const Address& a) noexcept { return a.kind == Address::Kind::IPv4 && a.bytes[0] == 127; }

// A host of this machine answers over the network and over the loopback: the loopback address alone stays.
bool take(std::vector<LanGame>& games, LanGame&& g) {
    for (LanGame& o : games) {
        const bool same = o.address == g.address;
        if (!same && (o.host_id != g.host_id || same_machine(o.address) == same_machine(g.address))) continue;
        if (!same && same_machine(o.address)) return false;
        if (same && o.name == g.name && o.players == g.players && o.max_players == g.max_players && o.host_id == g.host_id) return false;
        o = std::move(g);
        return true;
    }
    games.push_back(std::move(g));
    return true;
}

enum class Exchanged : std::uint8_t { Granted, Refused, Silent, Stopped };

Exchanged exchange(platform::UdpSocket& s, const platform::SocketAddress& host, lan_detail::JoinState& join, std::array<std::uint8_t, kConnectTokenBytes>& token, std::int64_t deadline,
                   const std::atomic<bool>* stop) {
    std::int64_t next_send = 0;
    std::array<std::uint8_t, 1500> buffer{};
    while (platform::monotonic_ns() < deadline) {
        if (stopped(stop)) return Exchanged::Stopped;
        if (platform::monotonic_ns() >= next_send) {
            (void)s.send_to(host, join.message);
            next_send = platform::monotonic_ns() + kJoinAgainNs;
        }
        if (!s.wait(10)) continue;
        platform::SocketAddress from;
        const std::ptrdiff_t n = s.recv_from(from, buffer);
        if (n <= 0 || !(from == host)) continue;
        switch (lan_detail::join_reply(join, std::span<const std::uint8_t>(buffer.data(), static_cast<std::size_t>(n)), token)) {
            case lan_detail::JoinReply::Ignored: continue;
            case lan_detail::JoinReply::Proof: next_send = 0; continue;
            case lan_detail::JoinReply::Granted: return Exchanged::Granted;
            case lan_detail::JoinReply::Refused: case lan_detail::JoinReply::Denied: return Exchanged::Refused;
        }
    }
    return Exchanged::Silent;
}

}  // namespace

bool lan_search(const LanSearch& search) {
    platform::UdpSocket s;
    if (!s.open(platform::SocketAddress{})) return false;
    (void)s.set_broadcast(true);
    platform::SocketAddress broadcast;
    broadcast.ip = {255, 255, 255, 255};
    broadcast.port = search.discovery_port;
    std::vector<LanGame> games;
    const std::int64_t deadline = platform::monotonic_ns() + std::int64_t{search.timeout_ms} * 1'000'000;
    std::int64_t next_ask = 0;
    std::array<std::uint8_t, 1500> buffer{};
    while (platform::monotonic_ns() < deadline && !stopped(search.stop)) {
        if (platform::monotonic_ns() >= next_ask) {
            ask(s, broadcast, search.protocol_id);
            for (const Address& a : search.extra) {
                platform::SocketAddress t;
                if (a.to(t)) ask(s, t, search.protocol_id);
            }
            next_ask = platform::monotonic_ns() + kAskAgainNs;
        }
        if (!s.wait(10)) continue;
        platform::SocketAddress from;
        const std::ptrdiff_t n = s.recv_from(from, buffer);
        if (n <= 0) continue;
        LanGame g;
        std::uint16_t port = 0;
        if (!lan_detail::parse_beacon(std::span<const std::uint8_t>(buffer.data(), static_cast<std::size_t>(n)), search.protocol_id, g, port)) continue;
        g.address = Address::from(from);
        g.address.port = port;
        if (take(games, std::move(g)) && search.changed) search.changed(games);
    }
    return true;
}

std::vector<LanGame> lan_discover(std::uint64_t protocol_id, int timeout_ms, std::uint16_t discovery_port, std::span<const Address> extra) {
    std::vector<LanGame> games;
    LanSearch search;
    search.protocol_id = protocol_id;
    search.timeout_ms = timeout_ms;
    search.discovery_port = discovery_port;
    search.extra = extra;
    search.changed = [&games](std::span<const LanGame> found) { games.assign(found.begin(), found.end()); };
    (void)lan_search(search);
    return games;
}

bool lan_join(const LanGame& game, std::uint64_t protocol_id, std::uint32_t join_code, std::uint16_t discovery_port, std::array<std::uint8_t, kConnectTokenBytes>& token, int timeout_ms) {
    lan_detail::JoinState join;
    if (!lan_detail::start_join(join, game, protocol_id, join_code)) return false;
    platform::UdpSocket s;
    platform::SocketAddress host;
    if (!s.open(platform::SocketAddress{}) || !game.address.to(host)) return false;
    host.port = discovery_port;
    return exchange(s, host, join, token, platform::monotonic_ns() + std::int64_t{timeout_ms} * 1'000'000, nullptr) == Exchanged::Granted;
}

void LanAsker::ask_again(std::int64_t now) {
    ask(socket_, host_, ask_.protocol_id);
    // a host answers its own protocol number alone, so a silent one is asked with the numbers beside this build's
    const std::int64_t number = static_cast<std::int64_t>(ask_.protocol_id & 0xFFFF);
    const bool others = asked_ != 0 && (asked_ < kOtherVersionsOften || asked_ % kOtherVersionsOften == 0);
    for (std::int64_t n = std::max<std::int64_t>(0, number - kOtherVersions); others && n <= std::min<std::int64_t>(0xFFFF, number + kOtherVersions); ++n)
        if (n != number) ask(socket_, host_, (ask_.protocol_id & ~std::uint64_t{0xFFFF}) | static_cast<std::uint64_t>(n));
    ++asked_;
    next_ask_ = now + kJoinAgainNs;
}

std::optional<LanAnswer> LanAsker::step(LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token) {
    if (stopped(ask_.stop)) return LanAnswer::Stopped;
    const std::int64_t now = platform::monotonic_ns();
    if (!socket_.open()) {
        if (!ask_.host.to(host_) || !socket_.open(platform::SocketAddress{})) return LanAnswer::NoAnswer;
        end_ = now + std::int64_t{ask_.timeout_ms} * 1'000'000;
    }
    std::array<std::uint8_t, 1500> buffer{};
    for (int k = 0; k < 256; ++k) {
        platform::SocketAddress from;
        const std::ptrdiff_t n = socket_.recv_from(from, buffer);
        if (n == platform::kPassedOver) continue;
        if (n <= 0) break;
        if (!(from == host_)) continue;
        const std::span<const std::uint8_t> datagram(buffer.data(), static_cast<std::size_t>(n));
        wire::Reader r(datagram);
        LanKind kind{};
        std::uint64_t protocol_id = 0;
        std::uint16_t port = 0;
        if (!read_header(r, kind, protocol_id) || !lan_detail::parse_beacon(datagram, protocol_id, game, port)) continue;
        if (protocol_id != ask_.protocol_id) return LanAnswer::OtherVersion;
        game.address = ask_.host;
        game.address.port = port;
        return join(game, token);
    }
    if (now < next_ask_) return std::nullopt;
    if (last_) return LanAnswer::NoAnswer;
    last_ = now >= end_;
    ask_again(now);
    return std::nullopt;
}

LanAnswer LanAsker::join(const LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token) {
    if (game.players >= game.max_players) return LanAnswer::Full;
    lan_detail::JoinState code;
    if (!lan_detail::start_join(code, game, ask_.protocol_id, ask_.join_code)) return LanAnswer::WrongCode;
    switch (exchange(socket_, host_, code, token, platform::monotonic_ns() + std::int64_t{ask_.code_ms} * 1'000'000, ask_.stop)) {
        case Exchanged::Granted: return LanAnswer::Granted;
        case Exchanged::Refused: return LanAnswer::WrongCode;
        case Exchanged::Silent: return LanAnswer::Waits;
        case Exchanged::Stopped: break;
    }
    return LanAnswer::Stopped;
}

LanAnswer lan_ask(const LanAsk& a, LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token) {
    LanAsker asker(a);
    for (;; asker.wait(10))
        if (const std::optional<LanAnswer> answer = asker.step(game, token)) return *answer;
}

}  // namespace jage::net
