#include <algorithm>
#include <utility>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>

#include "packet.hpp"
#include "session.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/time.hpp"
#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kHandshakeResend = 100'000'000;
// a gap between two updates longer than this is this process's own stall (a scene loading, a breakpoint): the rest of it is not the peer's silence
constexpr std::int64_t kHostStall = 250'000'000;
constexpr std::int64_t kAway = std::int64_t{kAwaySeconds} * kSecond, kStand = std::int64_t{kStandSeconds} * kSecond;
constexpr std::int64_t kToldAgain = 250'000'000;  // a connection that ended is told again at most this often
constexpr std::size_t kClosedKept = 64;           // at least so many ended connections are remembered, or one per slot
constexpr std::int64_t kPathRetry = 250'000'000;
constexpr std::int64_t kDisconnectGrace = 2 * kSecond;
constexpr std::uint32_t kMaxViolations = 32;
constexpr std::size_t kMaxPacketsPerFlush = 512;
constexpr std::size_t kMaxReceivesPerUpdate = 16384;
constexpr int kDisconnectRepeats = 3;
constexpr std::uint8_t kStatsPrefix = 0x0f;

std::uint64_t wall_unix() noexcept { return static_cast<std::uint64_t>(platform::wall_ns() / kSecond); }
std::string hex64(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return b;
}

struct Where {
    std::size_t link = 0;
    Address address;
    [[nodiscard]] bool operator==(const Where&) const noexcept = default;
};
struct WhereHash {
    std::size_t operator()(const Where& w) const noexcept { return static_cast<std::size_t>(w.address.hash() * 31 + w.link); }
};
struct MacHash {
    std::size_t operator()(const std::array<std::uint8_t, 16>& m) const noexcept {
        std::size_t h = 0;
        std::memcpy(&h, m.data(), sizeof h);
        return h;
    }
};

struct OwnedEvent {
    Event::Kind kind = Event::Kind::None;
    ClientIndex client = 0;
    std::uint8_t channel = 0;
    std::vector<std::uint8_t> data;
    DisconnectReason reason = DisconnectReason::None;
    std::uint16_t game_code = 0;
    std::uint64_t client_id = 0;
    bool by_peer = false;
};

void fill(Event& out, const OwnedEvent& e) {
    out.kind = e.kind;
    out.client = e.client;
    out.channel = e.channel;
    out.data = e.data;
    out.reason = e.reason;
    out.game_code = e.game_code;
    out.client_id = e.client_id;
    out.by_peer = e.by_peer;
}

std::size_t disconnect_plain(std::uint8_t* out, DisconnectReason reason, std::uint16_t game_code = 0) {
    out[0] = static_cast<std::uint8_t>(FrameType::Disconnect);
    out[1] = static_cast<std::uint8_t>(reason);
    out[2] = static_cast<std::uint8_t>(game_code);
    out[3] = static_cast<std::uint8_t>(game_code >> 8);
    return 4;
}

}  // namespace

std::string_view channel_kind_name(ChannelKind k) noexcept {
    switch (k) {
        case ChannelKind::ReliableOrdered: return "reliable-ordered";
        case ChannelKind::ReliableUnordered: return "reliable-unordered";
        case ChannelKind::UnreliableSequenced: return "unreliable-sequenced";
    }
    return "unknown";
}

std::string_view disconnect_reason_name(DisconnectReason r) noexcept {
    switch (r) {
        case DisconnectReason::None: return "none";
        case DisconnectReason::Requested: return "requested";
        case DisconnectReason::Timeout: return "timeout";
        case DisconnectReason::Denied: return "denied";
        case DisconnectReason::TokenExpired: return "token-expired";
        case DisconnectReason::ConnectFailed: return "connect-failed";
        case DisconnectReason::ProtocolError: return "protocol-error";
        case DisconnectReason::ServerShutdown: return "server-shutdown";
        case DisconnectReason::VersionMismatch: return "version-mismatch";
        case DisconnectReason::NotApproved: return "not-approved";
        case DisconnectReason::AuthenticationFailed: return "authentication-failed";
        case DisconnectReason::ClosedByPeer: return "closed-by-peer";
    }
    return "unknown";
}

std::string_view client_state_name(ClientState s) noexcept {
    switch (s) {
        case ClientState::Disconnected: return "disconnected";
        case ClientState::SendingRequest: return "sending-request";
        case ClientState::SendingResponse: return "sending-response";
        case ClientState::Connected: return "connected";
        case ClientState::Disconnecting: return "disconnecting";
    }
    return "unknown";
}

std::vector<ChannelConfig> Config::default_channels() {
    std::vector<ChannelConfig> c(3);
    c[0].kind = ChannelKind::ReliableOrdered;
    c[1].kind = ChannelKind::UnreliableSequenced;
    c[1].window_messages = 256;
    c[2].kind = ChannelKind::ReliableUnordered;
    return c;
}

// ---------------------------------------------------------------- server

struct Server::Impl {
    struct Pending {
        Nonce nonce{};
        Where where;
        std::uint64_t client_id = 0;
        Key c2s{}, s2c{};
        std::int64_t timeout_ns = 0, expire = 0, created = 0;
        std::array<std::uint8_t, kUserDataBytes> user{};
        std::uint64_t send_seq = 0, challenge = 0;
        ReplayWindow replay;
    };
    struct Slot {
        Nonce nonce{};
        bool used = false;
        Where where;
        std::uint64_t client_id = 0;
        std::uint64_t account = 0, character = 0;  // as its token names them
        bool beside = false;          // it came back: one place counts for it and its character's older connection
        std::uint32_t connection_id = 0;
        Key c2s{}, s2c{};
        Key token_c2s{};               // the handshake key: a repeated response still decrypts under it
        ReplayWindow replay, response_replay;
        std::uint64_t send_seq = 0;
        std::unique_ptr<Session> session;
        std::int64_t last_receive = 0, timeout_ns = 0, silence = 0;
        std::uint64_t newest = 0;      // the newest packet's sequence, which says whether the client stands or is away
        bool away = false, admitted = false;
        bool unread = false;           // its end waits in `events`: the owner still means the client that left by this place
        std::int64_t stands_since = -1;
        bool confirmed = false;
        bool candidate = false;
        Where candidate_where;
        std::uint64_t path_challenge = 0;
        std::int64_t challenge_sent = 0;
    };
    // A connection this server ended. Its notice can be lost: a client that still sends is told again.
    struct Closed {
        Key c2s{}, s2c{};
        std::uint64_t newest = 0, send_seq = 0;
        std::int64_t told = 0;
        DisconnectReason reason = DisconnectReason::None;
        std::uint16_t game_code = 0;
    };
    struct TokenUse {
        Where where;
        std::int64_t expire = 0;
    };
    struct Bucket {
        double tokens = 0;
        std::int64_t time = 0;
    };

    struct Arrival {
        std::uint64_t account;
        std::int64_t expires;
    };
    std::unordered_map<std::uint64_t, Arrival> arrivals;
    ServerConfig config;
    std::vector<Link*> links;
    std::vector<Slot> slots;
    std::unordered_map<Where, std::uint32_t, WhereHash> by_address;
    std::unordered_map<std::uint32_t, std::uint32_t> by_connection;
    std::unordered_map<std::uint32_t, Closed> closed;  // by connection id, the oldest leaves first
    std::deque<std::uint32_t> closed_order;
    std::unordered_map<Where, Pending, WhereHash> pending;
    std::unordered_map<std::array<std::uint8_t, 16>, TokenUse, MacHash> history;
    std::unordered_map<Address, Bucket, AddressHash> connect_rate;
    std::deque<OwnedEvent> events;
    std::size_t left_bytes = 0;            // the messages in `events`, which clients that left did not see read
    std::uint32_t unread_ends = 0;         // places whose end the owner has not read
    std::vector<std::uint32_t> read_ends;  // their ends were polled: free with the owner's next update
    bool told_full = false;
    OwnedEvent current;
    std::size_t cursor = 0;
    std::uint32_t connected = 0;
    std::uint32_t beside = 0;  // of them those beside an older connection of their character
    ServerStats stats;
    std::uint64_t denied_seq = random_u64() >> 16;
    std::uint64_t bytes_out = 0, bytes_in = 0;
    std::array<std::uint64_t, 256> stats_nonces{};
    std::size_t stats_nonce_at = 0, stats_in_window = 0;
    std::int64_t stats_window = 0;
    std::int64_t now = 0, last_update = -1;
    mutable std::recursive_mutex mutex;          // taken with Config::any_thread only
    std::int64_t owner_now = 0, owner_real = 0;  // the owner's latest update by its own clock and by the monotonic one
    std::int64_t kept_now = std::numeric_limits<std::int64_t>::min();  // how far keep_alive took the time
    std::int64_t away_since = 0;
    bool away = false, stands = false;
    ServerStats shown;
    std::array<std::uint8_t, kDatagramBuffer> in{}, plain{}, out{};
    std::array<std::uint8_t, kMaxPlaintext> payload{};
    // a refused request gets no answer (no key to answer under): its reason is a Warning, at most one per kind every 10 s
    enum class Refusal : std::uint8_t { Protocol, Expired, KeyId, Seal, Server, Count };
    struct RefusalLog {
        std::int64_t at = 0;
        std::uint64_t quiet = 0;
        bool logged = false;
    };
    std::array<RefusalLog, static_cast<std::size_t>(Refusal::Count)> refusal_log{};

    [[nodiscard]] bool refusal_due(Refusal kind) {
        RefusalLog& l = refusal_log[static_cast<std::size_t>(kind)];
        if (!l.logged || now - l.at >= 10 * kSecond) return true;
        ++l.quiet;
        return false;
    }
    void refused(Refusal kind, const Where& w, const std::string& why) {
        RefusalLog& l = refusal_log[static_cast<std::size_t>(kind)];
        std::string line = "refused the connection request of " + to_string(w.address) + ": " + why;
        if (l.quiet != 0) line += " (" + std::to_string(l.quiet) + " more of this kind since the last line)";
        l = RefusalLog{now, 0, true};
        core::emit(core::Severity::Warning, "net", line);
    }
    [[nodiscard]] std::string key_ids() const {
        std::string ids;
        for (const auto& [id, k] : config.token_keys) ids += (ids.empty() ? "" : " ") + std::to_string(id);
        return ids.empty() ? "none" : ids;
    }

    explicit Impl(ServerConfig c) : config(std::move(c)) {
        config.max_clients = std::clamp<std::uint32_t>(config.max_clients, 1, 65535);
        slots.resize(config.max_clients);
    }

    // a server no other thread calls takes no lock
    [[nodiscard]] std::unique_lock<std::recursive_mutex> hold() const {
        return config.transport.any_thread ? std::unique_lock(mutex) : std::unique_lock<std::recursive_mutex>();
    }

    void push(OwnedEvent&& e) {
        if (e.kind == Event::Kind::Message) left_bytes += e.data.size();
        events.push_back(std::move(e));
    }
    void tell_full(const std::string& what) {
        if (!told_full)
            core::emit(core::Severity::Warning, "net", "the main thread of this server stands, " + std::to_string(unread_ends) + " clients left and " + std::to_string(left_bytes) +
                                                           " bytes of their messages wait for it: " + what);
        told_full = true;
    }
    // While the owner stands nobody polls: each client that left keeps this much unread, so all of them stay within one client's bound.
    [[nodiscard]] std::size_t left_share() const noexcept {
        if (!stands) return std::numeric_limits<std::size_t>::max();
        return unread_ends < config.max_clients ? config.transport.max_pending_receive_bytes / config.max_clients : 0;
    }
    // The place of a new client: never one whose end is unread. While the owner stands as many ends wait as the server has places, one of a client.
    [[nodiscard]] std::int64_t free_place(std::uint64_t client_id) {
        std::int64_t place = -1;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const Slot& s = slots[i];
            if (stands && s.unread && s.client_id == client_id) return -1;
            if (place < 0 && !s.used && !s.unread) place = static_cast<std::int64_t>(i);
        }
        if (place >= 0) return place;
        if (slots.size() >= UINT16_MAX) return -1;
        if (stands && unread_ends >= config.max_clients) {
            tell_full("until it runs no new client joins");
            return -1;
        }
        return static_cast<std::int64_t>(slots.size());
    }

    // how long the client may be silent
    [[nodiscard]] std::int64_t patience(const Slot& s) const noexcept {
        const std::int64_t place = std::int64_t{std::min(config.away_seconds, kAwaySeconds)} * kSecond;
        return s.away && s.admitted ? std::max(s.timeout_ns, place) : s.timeout_ns;
    }

    std::uint64_t unix_now() const { return config.unix_seconds != nullptr ? config.unix_seconds() : wall_unix(); }

    void send_raw(const Where& w, std::span<const std::uint8_t> bytes) {
        bytes_out += bytes.size();
        (void)links[w.link]->send(w.address, bytes);
    }

    void send_sealed(const Where& w, PacketType type, std::uint32_t connection_id, std::uint64_t seq, const Key& key, std::span<const std::uint8_t> p) {
        const std::size_t n = seal_packet(type, connection_id, seq, key, config.transport.protocol_id, p, out);
        if (n != 0) send_raw(w, std::span<const std::uint8_t>(out.data(), n));
    }

    bool rate_allows(const Where& w) {
        Address key = links[w.link]->source(w.address);
        key.port = 0;
        if (connect_rate.size() >= 65536) connect_rate.clear();
        Bucket& b = connect_rate[key];
        const double rate = std::max<std::uint32_t>(config.connects_per_second, 1);
        if (b.time == 0) b.tokens = 2 * rate;
        b.tokens = std::min(2 * rate, b.tokens + rate * static_cast<double>(std::max<std::int64_t>(now - b.time, 0)) / 1e9);
        b.time = now;
        if (b.tokens < 1) return false;
        b.tokens -= 1;
        return true;
    }

    bool names_this_server(const PrivateToken& t) const {
        if (!config.check_server_address) return true;
        for (std::uint8_t i = 0; i < t.server_count; ++i) {
            if (config.public_addresses.empty()) {
                for (const Link* l : links)
                    if (l->local_address() == t.servers[i]) return true;
            }
            for (const Address& a : config.public_addresses)
                if (a == t.servers[i]) return true;
        }
        return false;
    }

    std::int64_t find_client(std::uint64_t client_id) const {
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (slots[i].used && slots[i].client_id == client_id) return static_cast<std::int64_t>(i);
        return -1;
    }

    // after a challenge the client's replay window follows the pending entry's sequence, so a denial continues it
    void deny(const Where& w, const Key& s2c) {
        std::uint8_t p[4];
        const std::size_t n = disconnect_plain(p, DisconnectReason::Denied);
        const auto it = pending.find(w);
        const std::uint64_t seq = it != pending.end() && it->second.s2c == s2c ? it->second.send_seq++ : denied_seq++;
        send_sealed(w, PacketType::Denied, 0, seq, s2c, std::span<const std::uint8_t>(p, n));
        ++stats.denied;
    }

    void handle_request(const Where& w, std::span<const std::uint8_t> d) {
        if (d.size() != kRequestBytes) { ++stats.dropped_malformed; return; }
        if (std::memcmp(d.data() + 1, kProtocolVersion.data(), kVersionBytes) != 0) { ++stats.dropped_token; return; }
        wire::Reader r(d.subspan(1 + kVersionBytes));
        std::uint64_t protocol_id = 0, expire = 0;
        std::uint8_t key_id = 0;
        Nonce nonce{};
        std::span<const std::uint8_t> sealed;
        r.u64(protocol_id);
        r.u64(expire);
        r.u8(key_id);
        r.copy(nonce);
        r.bytes(sealed, kSealedPrivateBytes);
        if (!r.ok()) { ++stats.dropped_token; return; }
        if (protocol_id != config.transport.protocol_id) {
            ++stats.dropped_token;
            if (refusal_due(Refusal::Protocol)) refused(Refusal::Protocol, w, "its token is for protocol id " + hex64(protocol_id) + ", this server's is " + hex64(config.transport.protocol_id) + " (another game or build)");
            return;
        }
        const std::uint64_t unix = unix_now();
        if (expire <= unix) {
            ++stats.dropped_expired;
            if (refusal_due(Refusal::Expired)) refused(Refusal::Expired, w, "its token of key id " + std::to_string(key_id) + " expired " + std::to_string(unix - expire) + " s ago");
            return;
        }
        if (by_address.contains(w)) { ++stats.dropped_unknown; return; }
        const Key* key = nullptr;
        for (const auto& [id, k] : config.token_keys)
            if (id == key_id) key = &k;
        if (key == nullptr) {
            ++stats.dropped_token;
            if (refusal_due(Refusal::KeyId)) refused(Refusal::KeyId, w, "its token's key id " + std::to_string(key_id) + " is none of this server's (" + key_ids() + ")");
            return;
        }
        PrivateToken token;
        if (!open_private_token(*key, protocol_id, expire, key_id, nonce, std::span<const std::uint8_t, kSealedPrivateBytes>(sealed.data(), kSealedPrivateBytes), token)) {
            ++stats.dropped_token;
            if (refusal_due(Refusal::Seal)) refused(Refusal::Seal, w, "its token of key id " + std::to_string(key_id) + " does not open with this server's key " + std::to_string(key_id) + " (sealed with another key)");
            return;
        }
        const bool relay = links[w.link]->relay();
        if (relay != RelayLink::is_address(token.servers[0]) ||
            (relay && (token.server_count != 1 || token.servers[0] != links[w.link]->local_address() || token.client_id != w.address.local_id()))) {
            ++stats.dropped_token;
            return;
        }
        if (!names_this_server(token)) {
            ++stats.dropped_token;
            if (refusal_due(Refusal::Server)) refused(Refusal::Server, w, "its token of key id " + std::to_string(key_id) + " names other servers than this one's public addresses");
            return;
        }
        if (!rate_allows(w)) { ++stats.dropped_rate; return; }  // after the seal opened: spoofed junk cannot drain a victim's bucket
        std::array<std::uint8_t, 16> mac{};
        std::memcpy(mac.data(), sealed.data() + kSealedPrivateBytes - kTagBytes, 16);
        if (auto it = history.find(mac); it != history.end() && it->second.expire > now && !(it->second.where == w)) { ++stats.dropped_replay; return; }
        if (find_client(token.client_id) >= 0) { deny(w, token.server_to_client); return; }
        if (!has_place(token.user_data)) { deny(w, token.server_to_client); return; }
        if (free_place(token.client_id) < 0) { ++stats.dropped_rate; return; }  // it asks again until its own timeout
        const std::int64_t expire_ns = now + static_cast<std::int64_t>(expire - unix) * kSecond;
        if (history.size() >= 4 * (slots.size() + config.max_pending)) std::erase_if(history, [&](const auto& e) { return e.second.expire <= now; });
        if (history.size() >= 4 * (slots.size() + config.max_pending)) { ++stats.dropped_rate; return; }
        history[mac] = {w, expire_ns};
        auto it = pending.find(w);
        if (it == pending.end()) {
            if (pending.size() >= config.max_pending) { ++stats.dropped_rate; return; }
            Pending p;
            p.where = w;
            p.client_id = token.client_id;
            p.c2s = token.client_to_server;
            p.s2c = token.server_to_client;
            p.timeout_ns = static_cast<std::int64_t>(token.timeout_seconds) * kSecond;
            p.expire = expire_ns;
            p.created = now;
            p.user = token.user_data;
            p.nonce = nonce;
            p.send_seq = random_u64() >> 16;
            p.challenge = random_u64();
            it = pending.emplace(w, p).first;
        }
        Pending& p = it->second;
        std::uint8_t c[8];
        wire::store_le64(c, p.challenge);
        send_sealed(w, PacketType::Challenge, 0, p.send_seq++, p.s2c, std::span<const std::uint8_t>(c, 8));
    }

    bool has_place(std::span<const std::uint8_t> user) const {
        if (connected >= UINT16_MAX) return false;
        if (taken() < config.max_clients) return true;
        const TokenClaims c = read_claims(user);
        if (c.account == 0 || c.character == 0) return false;
        const auto it = arrivals.find(c.character);
        return (it != arrivals.end() && it->second.account == c.account && it->second.expires > now) || comes_back(c);
    }

    // The places in use: a returning character and its older connection count as one.
    [[nodiscard]] std::size_t taken() const { return connected - beside + arrivals.size(); }

    // After one of a character's connections came or went: while there are two or more, one of them stands beside another.
    void count_pair(std::uint64_t account, std::uint64_t character) {
        if (account == 0 || character == 0) return;
        Slot *last = nullptr, *marked = nullptr;
        std::uint32_t n = 0;
        for (Slot& s : slots) {
            if (!s.used || s.account != account || s.character != character) continue;
            ++n;
            last = &s;
            if (s.beside) marked = &s;
        }
        if (n > 1 && marked == nullptr) last->beside = true, ++beside;
        if (n == 1 && marked != nullptr) marked->beside = false, --beside;
    }

    // A player whose one connection still counts takes their own place. The owner ends the older one; until then no third gets in.
    bool comes_back(const TokenClaims& c) const {
        return std::count_if(slots.begin(), slots.end(), [&](const Slot& s) { return s.used && s.account == c.account && s.character == c.character; }) == 1;
    }

    void handle_response(Pending& p, std::span<const std::uint8_t> plain_bytes) {
        if (plain_bytes.size() != 8) { ++stats.dropped_malformed; return; }
        std::uint64_t v = 0;
        wire::Reader(plain_bytes).u64(v);
        if (v != p.challenge) { ++stats.dropped_token; return; }
        if (find_client(p.client_id) >= 0 || !has_place(p.user)) {
            deny(p.where, p.s2c);
            pending.erase(p.where);
            return;
        }
        const std::int64_t place = free_place(p.client_id);
        if (place < 0) { ++stats.dropped_rate; return; }
        const auto index = static_cast<std::uint32_t>(place);
        const TokenClaims claims = read_claims(p.user);
        if (const auto it = arrivals.find(claims.character); it != arrivals.end() && it->second.account == claims.account) arrivals.erase(it);
        if (index == slots.size()) slots.emplace_back();
        Slot& s = slots[index];
        s = Slot{};
        s.used = true;
        s.where = p.where;
        s.client_id = p.client_id;
        s.account = claims.account;
        s.character = claims.character;
        s.nonce = p.nonce;
        do s.connection_id = static_cast<std::uint32_t>(random_u64());
        while (s.connection_id == 0 || by_connection.contains(s.connection_id) || closed.contains(s.connection_id));
        s.c2s = session_key(p.c2s, p.challenge);  // a token used again gets new keys: old packets never decrypt
        s.s2c = session_key(p.s2c, p.challenge);
        s.token_c2s = p.c2s;
        s.response_replay = p.replay;
        s.send_seq = p.send_seq;
        s.session = std::make_unique<Session>(config.transport, now);
        s.session->queue_welcome(static_cast<std::uint16_t>(index), static_cast<std::uint16_t>(slots.size()), s.connection_id);
        s.session->set_away(away);
        s.session->set_standing(stands);
        s.last_receive = now;
        s.silence = 0;
        s.timeout_ns = p.timeout_ns;
        by_address[s.where] = index;
        by_connection[s.connection_id] = index;
        links[s.where.link]->joined(s.where.address);
        ++connected;
        count_pair(s.account, s.character);
        ++stats.connects;
        OwnedEvent e;
        e.kind = Event::Kind::Connected;
        e.client = index;
        e.client_id = s.client_id;
        e.data.assign(p.user.begin(), p.user.end());
        push(std::move(e));
        pending.erase(p.where);
    }

    void send_disconnect(const Where& w, std::uint32_t connection_id, Closed& c) {
        std::uint8_t p[4];
        const std::size_t n = disconnect_plain(p, c.reason, c.game_code);
        for (int i = 0; i < kDisconnectRepeats; ++i) send_sealed(w, PacketType::Payload, connection_id, c.send_seq++, c.s2c, std::span<const std::uint8_t>(p, n));
        c.told = now;
    }

    // A client whose connection ended here and which goes on sending reads the reason it missed.
    void tell_closed(const Where& w, const Header& h, std::span<const std::uint8_t> d) {
        const auto it = closed.find(h.connection_id);
        if (it == closed.end() || h.seq <= it->second.newest || now - it->second.told < kToldAgain) return;
        if (open_packet(h, d, it->second.c2s, config.transport.protocol_id, plain) < 0) return;
        it->second.newest = h.seq;
        send_disconnect(w, h.connection_id, it->second);
    }

    void drop(std::uint32_t index, DisconnectReason reason, bool notify, std::uint16_t game_code = 0) {
        Slot& s = slots[index];
        if (!s.used) return;
        if (notify) {
            Closed c{s.c2s, s.s2c, s.newest, s.send_seq, now, reason, game_code};
            send_disconnect(s.where, s.connection_id, c);
            if (closed_order.size() >= std::max(kClosedKept, slots.size())) {
                closed.erase(closed_order.front());
                closed_order.pop_front();
            }
            closed.emplace(s.connection_id, c);
            closed_order.push_back(s.connection_id);
        }
        std::uint8_t channel = 0;
        std::span<const std::uint8_t> data;
        // what a peer that broke the protocol sent before goes unread
        const std::size_t share = left_share();
        std::size_t left = 0;
        while (reason != DisconnectReason::ProtocolError && s.session->poll(channel, data)) {
            if ((left += data.size()) > share) {
                tell_full("the unread messages of a client that leaves are dropped past " + std::to_string(share) + " bytes");
                break;
            }
            OwnedEvent e;
            e.kind = Event::Kind::Message;
            e.client = index;
            e.channel = channel;
            e.client_id = s.client_id;
            e.data.assign(data.begin(), data.end());
            push(std::move(e));
        }
        OwnedEvent e;
        e.kind = Event::Kind::Disconnected;
        e.client = index;
        e.reason = reason;
        e.game_code = game_code;
        e.client_id = s.client_id;
        e.by_peer = !notify;
        push(std::move(e));
        if (reason == DisconnectReason::Timeout) ++stats.timeouts;
        links[s.where.link]->disconnected(s.where.address);
        by_address.erase(s.where);
        by_connection.erase(s.connection_id);
        s.used = false;
        s.unread = true;
        ++unread_ends;
        s.session.reset();
        --connected;
        if (beside == 0) return;
        if (std::exchange(s.beside, false)) --beside;
        count_pair(s.account, s.character);
    }

    void send_path_challenge(std::uint32_t index, const Where& w) {
        Slot& s = slots[index];
        s.candidate = true;
        s.candidate_where = w;
        s.path_challenge = random_u64();
        s.challenge_sent = now;
        std::uint8_t p[9];
        p[0] = static_cast<std::uint8_t>(FrameType::PathChallenge);
        wire::store_le64(p + 1, s.path_challenge);
        s.session->note_sent(s.send_seq);
        send_sealed(w, PacketType::Payload, s.connection_id, s.send_seq++, s.s2c, std::span<const std::uint8_t>(p, 9));
    }

    // false when the tag does not verify under this slot's keys (the caller may try the connection id)
    bool handle_connected(std::uint32_t index, const Where& w, const Header& h, std::span<const std::uint8_t> d) {
        Slot& s = slots[index];
        if (!(w == s.where) && (links[w.link]->relay() || links[s.where.link]->relay())) return false;
        if (h.type == PacketType::Response) {  // the client repeats its response until the welcome arrives
            const std::ptrdiff_t n = open_packet(h, d, s.token_c2s, config.transport.protocol_id, plain);
            if (n < 0) return false;
            if (s.response_replay.seen(h.seq)) ++stats.dropped_replay;
            else s.response_replay.mark(h.seq), ++stats.repeated_responses;
            return true;
        }
        if (h.type != PacketType::Payload) { ++stats.dropped_unknown; return true; }
        const std::ptrdiff_t n = open_packet(h, d, s.c2s, config.transport.protocol_id, plain);
        if (n < 0) return false;
        if (s.replay.seen(h.seq)) { ++stats.dropped_replay; return true; }
        s.replay.mark(h.seq);
        Control c;
        const bool read = s.session->read(h.seq, std::span<const std::uint8_t>(plain.data(), static_cast<std::size_t>(n)), now, c);
        if (!read) ++stats.dropped_malformed;
        s.silence = std::max(s.silence, now - s.last_receive);
        s.last_receive = now;
        if (read && h.seq >= s.newest) {
            s.newest = h.seq;
            s.away = c.away;
            if (!c.away && !c.standing) s.stands_since = -1;
            else if (s.stands_since < 0) s.stands_since = now;
        }
        if (!s.confirmed) {
            s.confirmed = true;
            s.session->stop_welcome();
        }
        if (c.path_challenge) s.session->queue_path_response(c.challenge);
        if (!(w == s.where)) {
            if (c.path_response && s.candidate && s.candidate_where == w && c.response == s.path_challenge && !by_address.contains(w)) {
                by_address.erase(s.where);
                by_address[w] = index;
                links[s.where.link]->disconnected(s.where.address);
                links[w.link]->joined(w.address);
                s.where = w;
                s.candidate = false;
                s.session->reset_path();
                s.session->count_migration();
                ++stats.migrations;
            } else if (!s.candidate || !(s.candidate_where == w) || now - s.challenge_sent >= kPathRetry) {
                send_path_challenge(index, w);
            }
        }
        if (c.disconnect) {
            drop(index, c.reason == DisconnectReason::None ? DisconnectReason::Requested : c.reason, false);
            return true;
        }
        if (s.session->must_close() || s.session->violations() > kMaxViolations || s.session->pending_receive_bytes() > config.transport.max_pending_receive_bytes)
            drop(index, DisconnectReason::ProtocolError, true);
        return true;
    }

    void handle_stats(const Where& w, std::span<const std::uint8_t> d) {
        if (d.size() != kMaxDatagram) { ++stats.dropped_malformed; return; }
        wire::Reader r(d.subspan(1));
        std::uint64_t unix = 0, nonce = 0;
        std::uint8_t key_id = 0;
        std::span<const std::uint8_t> mac;
        r.u64(unix);
        r.u64(nonce);
        r.u8(key_id);
        r.bytes(mac, 32);
        const Key* key = nullptr;
        for (const auto& [id, k] : config.token_keys)
            if (id == key_id) key = &k;
        const std::uint64_t t = unix_now();
        if (key == nullptr || unix + 60 < t || unix > t + 60) { ++stats.dropped_token; return; }
        const Mac expect = hmac_sha256(*key, d.subspan(1, 17));
        if (!constant_time_equal(expect, mac) || std::find(stats_nonces.begin(), stats_nonces.end(), nonce) != stats_nonces.end()) { ++stats.dropped_token; return; }
        if (now - stats_window >= 120 * kSecond) stats_window = now, stats_in_window = 0;
        if (!rate_allows(w) || stats_in_window >= stats_nonces.size()) { ++stats.dropped_rate; return; }  // the nonce ring outlives the 60 s window
        ++stats_in_window;
        stats_nonces[stats_nonce_at++ % stats_nonces.size()] = nonce;
        ++stats.stats_queries;
        char text[kMaxDatagram];
        int n = std::snprintf(text, sizeof text,
                              "{\"clients\":%u,\"max_clients\":%u,\"slots\":%zu,\"packets_received\":%llu,\"dropped\":%llu,\"connects\":%llu,\"denied\":%llu,\"timeouts\":%llu,\"migrations\":%llu,\"connections\":[",
                              connected, config.max_clients, slots.size(), static_cast<unsigned long long>(stats.packets_received), static_cast<unsigned long long>(stats.packets_dropped),
                              static_cast<unsigned long long>(stats.connects), static_cast<unsigned long long>(stats.denied), static_cast<unsigned long long>(stats.timeouts),
                              static_cast<unsigned long long>(stats.migrations));
        bool first = true;
        for (std::size_t i = 0; i < slots.size() && n > 0; ++i) {
            if (!slots[i].used) continue;
            const ConnectionStats c = slots[i].session->stats(now);
            const auto& route = slots[i].where;
            const auto* link = links[route.link];
            const auto q = link->quality(route.address);
            char row[384];
            const int m = std::snprintf(row, sizeof row, "%s{\"client\":%zu,\"id\":%llu,\"address\":\"%s\",\"rtt_ms\":%.2f,\"loss\":%.4f,\"send_kbps\":%.1f,\"receive_kbps\":%.1f,"
                                        "\"relay\":%s,\"ping_ms\":%d,\"loss_ppm\":%d,\"pop\":%u}",
                                        first ? "" : ",", i, static_cast<unsigned long long>(slots[i].client_id), to_string(route.address).c_str(), c.rtt_ms, c.loss,
                                        c.send_kbps, c.receive_kbps, link->relay() && !link->direct(route.address) ? "true" : "false", q.ping_ms, q.loss_ppm, q.pop);
            if (m <= 0 || m >= static_cast<int>(sizeof row) || n + m + 3 >= static_cast<int>(sizeof text) - 1) break;
            std::memcpy(text + n, row, static_cast<std::size_t>(m));
            n += m;
            first = false;
        }
        if (n <= 0) return;
        n += std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), "]}");
        std::array<std::uint8_t, kMaxDatagram> reply{};
        reply[0] = kStatsPrefix;
        const std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(n), reply.size() - 1);
        std::memcpy(reply.data() + 1, text, len);
        send_raw(w, std::span<const std::uint8_t>(reply.data(), len + 1));
    }

    void handle(std::size_t link, const Address& from, std::span<const std::uint8_t> d) {
        ++stats.packets_received;
        bytes_in += d.size();
        if (d.empty() || d.size() > kMaxDatagram) { ++stats.dropped_malformed; return; }
        const Where w{link, from};
        if (d[0] == kStatsPrefix) { handle_stats(w, d); return; }
        if ((d[0] & 0x0f) == static_cast<std::uint8_t>(PacketType::Request)) { handle_request(w, d); return; }
        Header h;
        if (!parse_header(d, h)) { ++stats.dropped_malformed; return; }
        if (auto it = by_address.find(w); it != by_address.end()) {
            const std::uint32_t slot = it->second;
            if (handle_connected(slot, w, h, d)) return;
            // another client can sit behind this address now (a NAT reused it): its connection id still finds it
            if (h.connection_id != 0 && h.type == PacketType::Payload) {
                if (auto other = by_connection.find(h.connection_id); other != by_connection.end() && other->second != slot && handle_connected(other->second, w, h, d)) return;
            }
            ++stats.dropped_decrypt;
            return;
        }
        if (auto it = pending.find(w); it != pending.end()) {
            if (h.type != PacketType::Response) { ++stats.dropped_unknown; return; }
            Pending& p = it->second;
            if (p.replay.seen(h.seq)) { ++stats.dropped_replay; return; }
            const std::ptrdiff_t n = open_packet(h, d, p.c2s, config.transport.protocol_id, plain);
            if (n < 0) { ++stats.dropped_decrypt; return; }
            p.replay.mark(h.seq);
            handle_response(p, std::span<const std::uint8_t>(plain.data(), static_cast<std::size_t>(n)));
            return;
        }
        if (h.connection_id != 0 && h.type == PacketType::Payload) {
            if (auto it = by_connection.find(h.connection_id); it != by_connection.end()) {
                if (!handle_connected(it->second, w, h, d)) ++stats.dropped_decrypt;
                return;
            }
            tell_closed(w, h, d);
        }
        ++stats.dropped_unknown;
    }

    void flush(std::uint32_t index, bool force = false) {
        Slot& s = slots[index];
        bool keepalive = force || now - s.session->last_send() >= config.transport.keepalive_ns;
        const std::size_t room = std::clamp(links[s.where.link]->max_datagram(s.where.address), kMinDatagram, kMaxDatagram) - kPacketOverhead;
        for (std::size_t k = 0; k < kMaxPacketsPerFlush; ++k) {
            const std::size_t n = s.session->write(s.send_seq, now, std::span<std::uint8_t>(payload.data(), room), keepalive);
            if (n == 0) break;
            send_sealed(s.where, PacketType::Payload, s.connection_id, s.send_seq++, s.s2c, std::span<const std::uint8_t>(payload.data(), n));
            keepalive = false;
        }
    }

    void advance(std::int64_t now_ns, bool standing);
    void exchange() {
        for (Link* l : links)
            if (l->any_thread()) l->exchange();
    }
    void keep_alive(std::int64_t now_ns) {
        if (last_update < 0 || now_ns - owner_now > kStand) return;
        kept_now = std::max(now_ns, now);
        exchange();
        advance(kept_now, true);
        exchange();
    }
};

Server::Server(ServerConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Server::~Server() = default;

bool Server::configure_before_listen(ServerConfig config) {
    if (!impl_->links.empty() || config.max_clients == 0 || config.max_clients > UINT16_MAX) return false;
    impl_->slots.resize(config.max_clients);
    impl_->config = std::move(config);
    return true;
}

void Server::reserve_snapshot(ClientIndex client, std::uint8_t channel, std::uint32_t bytes, std::uint32_t hz) {
    const auto lock = impl_->hold();
    if (impl_->config.transport.bandwidth_kbps && connected(client)) impl_->slots[client].session->reserve_snapshot(channel, bytes, hz);
}

void Server::forget_pending(Link& link, const Address& address) {
    const auto lock = impl_->hold();
    for (std::size_t i = 0; i < impl_->links.size(); ++i)
        if (impl_->links[i] == &link) impl_->pending.erase(Where{i, address});
}

void Server::add_link(Link& link) {
    const auto lock = impl_->hold();
    impl_->links.push_back(&link);
}

bool Server::any_thread_link() const noexcept {
    const auto lock = impl_->hold();
    return std::ranges::any_of(impl_->links, [](const Link* l) { return l->any_thread(); });
}

void Server::update(std::int64_t now_ns) {
    JAGE_PROFILE_ZONE("net.server.update", "net");
    Impl& m = *impl_;
    const auto lock = m.hold();
    now_ns = std::max(now_ns, m.kept_now);
    // what every client sent while the owner stood waits for this update
    if (const std::int64_t stood = m.last_update >= 0 ? now_ns - m.owner_now : 0; stood > kHostStall)
        for (Impl::Slot& s : m.slots)
            if (s.used) s.silence = std::max(s.silence, stood);
    m.owner_now = now_ns;
    m.owner_real = platform::monotonic_ns();
    // the owner is back from the events that held these ends: nothing of his means the clients that left any more
    for (const std::uint32_t i : m.read_ends) m.slots[i].unread = false;
    m.unread_ends -= static_cast<std::uint32_t>(m.read_ends.size());
    m.read_ends.clear();
    m.advance(now_ns, false);
}

void Server::keep_alive(std::int64_t now_ns) {
    const auto lock = impl_->hold();
    impl_->keep_alive(now_ns);
}

void Server::keep_alive() {
    Impl& m = *impl_;
    if (!m.config.transport.any_thread) return;
    std::unique_lock lock(m.mutex, std::try_to_lock);
    if (!lock) return;  // the owner is here
    if (const std::int64_t stood = platform::monotonic_ns() - m.owner_real; stood > kHostStall) m.keep_alive(m.owner_now + stood);
}

void Server::set_away(bool away) {
    Impl& m = *impl_;
    const auto lock = m.hold();
    if (m.away == away) return;
    m.away = away;
    const bool long_away = !away && platform::continuous_ns() - m.away_since > kSecond;
    if (away) m.away_since = platform::continuous_ns();
    for (Impl::Slot& s : m.slots)
        if (s.used) s.session->set_away(away);
    for (Link* l : m.links)
        if (long_away) l->reopen(true);
    for (int k = 0; away && k < kDisconnectRepeats; ++k)
        for (std::uint32_t i = 0; i < m.slots.size(); ++i)
            if (m.slots[i].used) m.flush(i, true);
}

void Server::Impl::advance(std::int64_t now_ns, bool standing) {
    Impl& m = *this;
    const std::int64_t gap = m.last_update >= 0 ? now_ns - m.last_update : 0;
    m.now = now_ns;
    m.last_update = now_ns;
    // only the owner's thread moves this link's datagrams: its peers wait as long as the owner does
    const auto waits = [&](std::size_t link) { return standing && !m.links[link]->any_thread(); };
    if (standing || gap > kHostStall) {
        for (Slot& s : m.slots)
            if (s.used) s.last_receive += waits(s.where.link) ? gap : std::max<std::int64_t>(gap - kHostStall, 0);
        for (auto& [w, p] : m.pending)
            if (waits(w.link)) p.created += gap;
    }
    if (standing != m.stands) {
        m.stands = standing;
        m.told_full = false;
        for (Slot& s : m.slots)
            if (s.used) s.session->set_standing(standing);
    }
    std::erase_if(m.arrivals, [&](const auto& pair) { return pair.second.expires <= now_ns; });
    const std::uint64_t out_before = m.bytes_out, in_before = m.bytes_in;
    std::uint64_t passed_over = 0;
    {
        JAGE_PROFILE_ZONE("net.server.receive", "net");
        for (std::size_t l = 0; l < m.links.size(); ++l) {
            if (waits(l)) continue;
            Link& link = *m.links[l];
            const std::uint64_t before = link.passed_over();
            for (std::size_t k = 0; k + (link.passed_over() - before) < kMaxReceivesPerUpdate; ++k) {
                Address from;
                const std::ptrdiff_t n = link.receive(from, m.in);
                if (n == platform::kPassedOver) continue;
                if (n <= 0) break;
                m.handle(l, from, std::span<const std::uint8_t>(m.in.data(), static_cast<std::size_t>(n)));
            }
            passed_over += link.passed_over() - before;
        }
        m.stats.passed_over += passed_over;
        m.stats.packets_received += passed_over;
    }
    std::erase_if(m.pending, [&](const auto& e) { return now_ns >= e.second.expire || now_ns - e.second.created > e.second.timeout_ns; });
    {
        JAGE_PROFILE_ZONE("net.server.send", "net");
        for (std::uint32_t i = 0; i < m.slots.size(); ++i) {
            Slot& s = m.slots[i];
            if (!s.used || waits(s.where.link)) continue;
            if (now_ns - s.last_receive > m.patience(s)) {
                m.drop(i, DisconnectReason::Timeout, true);
                continue;
            }
            s.session->update(now_ns);
            m.flush(i);
        }
    }
    ServerStats& st = m.stats;
    st.packets_dropped = st.passed_over + st.dropped_malformed + st.dropped_token + st.dropped_expired + st.dropped_replay + st.dropped_decrypt + st.dropped_rate + st.dropped_unknown;
    st.pending_handshakes = m.pending.size();
    st.token_history = m.history.size();
    core::counter("net.server.clients", "net", m.connected);
    core::counter("net.server.passed_over", "net", static_cast<std::int64_t>(passed_over));
    core::counter("net.server.bytes_sent", "net", static_cast<std::int64_t>(m.bytes_out - out_before));
    core::counter("net.server.bytes_received", "net", static_cast<std::int64_t>(m.bytes_in - in_before));
}

bool Server::poll(Event& out) {
    Impl& m = *impl_;
    const auto lock = m.hold();
    if (!m.events.empty()) {
        m.current = std::move(m.events.front());
        m.events.pop_front();
        if (m.current.kind == Event::Kind::Message) m.left_bytes -= m.current.data.size();
        if (m.current.kind == Event::Kind::Disconnected) m.read_ends.push_back(m.current.client);
        fill(out, m.current);
        return true;
    }
    for (std::size_t k = 0; k < m.slots.size(); ++k) {
        const std::size_t i = (m.cursor + k) % m.slots.size();
        Impl::Slot& s = m.slots[i];
        std::uint8_t channel = 0;
        std::span<const std::uint8_t> data;
        if (s.used && s.session->poll(channel, data)) {
            out = Event{};
            out.kind = Event::Kind::Message;
            out.client = static_cast<ClientIndex>(i);
            out.channel = channel;
            out.data = data;
            out.client_id = s.client_id;
            m.cursor = i;
            if (!lock.owns_lock()) return true;
            // a copy: the keep-alive thread may end the connection while the owner reads
            m.current.data.assign(data.begin(), data.end());
            out.data = m.current.data;
            return true;
        }
    }
    return false;
}

SendResult Server::send(ClientIndex client, std::uint8_t channel, std::span<const std::uint8_t> message) {
    const auto lock = impl_->hold();
    if (client >= impl_->slots.size() || !impl_->slots[client].used) return SendResult::NotConnected;
    return impl_->slots[client].session->send(channel, message, impl_->now);
}

void Server::disconnect(ClientIndex client, std::uint16_t game_code) {
    const auto lock = impl_->hold();
    if (client < impl_->slots.size()) impl_->drop(client, DisconnectReason::Requested, true, game_code);
}
void Server::disconnect(ClientIndex client, DisconnectReason reason, std::uint16_t game_code) {
    const auto lock = impl_->hold();
    if (reason == DisconnectReason::None || reason > kLastWireReason) reason = DisconnectReason::Requested;
    if (client < impl_->slots.size()) impl_->drop(client, reason, true, game_code);
}

void Server::shutdown() {
    const auto lock = impl_->hold();
    for (std::uint32_t i = 0; i < impl_->slots.size(); ++i) impl_->drop(i, DisconnectReason::ServerShutdown, true);
    impl_->pending.clear();
}

void Server::admit(ClientIndex client) {
    const auto lock = impl_->hold();
    if (connected(client)) impl_->slots[client].admitted = true;
}

bool Server::connected(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return client < impl_->slots.size() && impl_->slots[client].used;
}
std::int64_t Server::take_silence(ClientIndex client) noexcept {
    const auto lock = impl_->hold();
    return client < impl_->slots.size() && impl_->slots[client].used ? std::exchange(impl_->slots[client].silence, 0) : 0;
}
bool Server::events_pending() const noexcept {
    const auto lock = impl_->hold();
    return !impl_->events.empty();
}
std::uint32_t Server::login_limit() const noexcept { return impl_->config.max_clients; }

bool Server::handover_room(bool game) const noexcept {
    const auto lock = impl_->hold();
    return game ? impl_->connected + impl_->arrivals.size() < UINT16_MAX : impl_->taken() < impl_->config.max_clients;
}
Nonce Server::connect_nonce(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return client < impl_->slots.size() && impl_->slots[client].used ? impl_->slots[client].nonce : Nonce{};
}

bool Server::reserve_handover(std::uint64_t account, std::uint64_t character, bool game) {
    auto& m = *impl_;
    const auto lock = m.hold();
    if (!account || !character) return false;
    const auto it = m.arrivals.find(character);
    if (it != m.arrivals.end()) {
        if (it->second.account != account) return false;
    } else if (!handover_room(game)) return false;
    m.arrivals[character] = Impl::Arrival{account, m.now + 30 * kSecond};
    return true;
}

bool Server::release_handover(std::uint64_t account, std::uint64_t character) {
    auto& m = *impl_;
    const auto lock = m.hold();
    const auto it = m.arrivals.find(character);
    if (it == m.arrivals.end() || it->second.account != account) return false;
    m.arrivals.erase(it);
    return true;
}

std::uint32_t Server::client_count() const noexcept {
    const auto lock = impl_->hold();
    return impl_->connected;
}
std::uint32_t Server::max_clients() const noexcept {
    const auto lock = impl_->hold();
    return static_cast<std::uint32_t>(impl_->slots.size());
}
std::int64_t Server::client_stood_ns(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    if (client >= impl_->slots.size() || !impl_->slots[client].used || impl_->slots[client].stands_since < 0) return -1;
    return impl_->now - impl_->slots[client].stands_since;
}
std::int64_t Server::client_timeout_ns(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return client < impl_->slots.size() && impl_->slots[client].used ? impl_->slots[client].timeout_ns : 0;
}
std::uint64_t Server::client_id(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return connected(client) ? impl_->slots[client].client_id : 0;
}
Address Server::client_address(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return connected(client) ? impl_->slots[client].where.address : Address{};
}
Address Server::client_remote(ClientIndex client) const {
    const auto lock = impl_->hold();
    if (!connected(client)) return {};
    const auto& where = impl_->slots[client].where;
    return impl_->links[where.link]->remote(where.address);
}
ConnectionStats Server::connection_stats(ClientIndex client) const {
    const auto lock = impl_->hold();
    if (!connected(client)) return {};
    const auto& slot = impl_->slots[client];
    auto stats = slot.session->stats(impl_->now);
    stats.relay = impl_->links[slot.where.link]->quality(slot.where.address);
    return stats;
}
std::size_t Server::send_budget(ClientIndex client) const noexcept {
    const auto lock = impl_->hold();
    return connected(client) ? impl_->slots[client].session->send_budget(impl_->now) : 0;
}
const ServerStats& Server::stats() const noexcept JAGE_LIFETIMEBOUND {
    const auto lock = impl_->hold();
    if (!lock.owns_lock()) return impl_->stats;
    impl_->shown = impl_->stats;
    return impl_->shown;
}

// ---------------------------------------------------------------- client

struct Client::Impl {
    Link* link;
    Config config;
    ConnectToken token;
    std::array<Address, kMaxTokenServers> servers{};
    std::size_t server_count = 0, server = 0;
    ClientState state = ClientState::Disconnected;
    DisconnectReason reason = DisconnectReason::None;
    DisconnectReason close_reason = DisconnectReason::Requested;  // what a graceful disconnect tells the server
    std::int64_t now = 0, server_deadline = 0, token_deadline = 0, last_handshake = 0, last_receive = 0, timeout_ns = 0, disconnect_deadline = 0;
    std::uint64_t challenge = 0, send_seq = 0;
    std::uint32_t connection_id = 0;
    ClientIndex index = 0;
    Key c2s{}, s2c{};                          // the session keys, once a challenge arrived
    bool keyed = false;
    std::int64_t response_since = 0;
    std::int64_t last_update = -1;             // the handshake's deadline starts at the first update
    std::recursive_mutex mutex;                // the owner's thread against the keep-alive thread; a link asks the client from inside its receive
    std::int64_t owner_now = 0, owner_real = 0;  // the owner's latest update by its own clock and by the monotonic one
    std::int64_t kept_now = -1;                // how far keep_alive took the time since the connect
    std::int64_t away_since = 0;
    bool away = false;
    std::uint64_t newest = 0;                  // the newest packet's sequence, which says whether the server stands or is away
    bool server_away = false;
    std::int64_t server_stands_since = -1;
    ReplayWindow handshake_replay, replay;     // packets under the token's keys, packets under the session keys
    std::unique_ptr<Session> session;
    std::array<std::uint8_t, kRequestBytes> request{};
    ConnectAttempt attempt, owner_attempt;
    std::deque<OwnedEvent> events;
    OwnedEvent current;
    std::array<std::uint8_t, kDatagramBuffer> in{}, plain{}, out{};
    std::array<std::uint8_t, kMaxPlaintext> payload{};

    Impl(Link& l, Config c) : link(&l), config(std::move(c)) {}

    bool send_sealed(PacketType type, std::span<const std::uint8_t> p) {
        const std::uint64_t seq = send_seq++;
        if (session) session->note_sent(seq);
        const Key& key = type == PacketType::Payload ? c2s : token.client_to_server;
        const std::size_t n = seal_packet(type, connection_id, seq, key, config.protocol_id, p, out);
        return n != 0 && link->send(servers[server], std::span<const std::uint8_t>(out.data(), n));
    }

    void note_handshake_send(bool taken) {
        if (taken) {
            ++attempt.sent;
            attempt.sent_to = servers[server];
            return;
        }
        ++attempt.failed;
        attempt.failed_to = servers[server];
        attempt.failure = link->send_failure();
    }

    // The first request finds a session that still opens, or one that has ended; the reason comes with the link's end.
    void note_link_end() {
        if (platform::SendFailure f = link->send_failure(); !f.text.empty()) attempt.failure = std::move(f);
    }

    void finish(DisconnectReason why, bool notify, std::uint16_t game_code = 0, bool by_peer = false) {
        if (notify && (state == ClientState::Connected || state == ClientState::Disconnecting)) {
            std::uint8_t p[4];
            const std::size_t n = disconnect_plain(p, why, game_code);
            for (int i = 0; i < kDisconnectRepeats; ++i) (void)send_sealed(PacketType::Payload, std::span<const std::uint8_t>(p, n));
        }
        if (session) {
            std::uint8_t channel = 0;
            std::span<const std::uint8_t> data;
            while (session->poll(channel, data)) {
                OwnedEvent e;
                e.kind = Event::Kind::Message;
                e.channel = channel;
                e.client = index;
                e.data.assign(data.begin(), data.end());
                events.push_back(std::move(e));
            }
        }
        OwnedEvent e;
        e.kind = Event::Kind::Disconnected;
        e.client = index;
        e.reason = why;
        e.game_code = game_code;
        e.by_peer = by_peer;
        events.push_back(std::move(e));
        state = ClientState::Disconnected;
        reason = why;
    }

    void start_server(std::size_t i) {
        server = i;
        state = ClientState::SendingRequest;
        server_deadline = now + timeout_ns;
        last_handshake = now - kHandshakeResend;
        handshake_replay = replay = ReplayWindow{};
        note_server(0, {});
        keyed = false;
        connection_id = 0;
    }

    void note_server(std::uint64_t seq, const Control& c) {
        newest = seq;
        server_away = c.away;
        if (!c.away && !c.standing) server_stands_since = -1;
        else if (server_stands_since < 0) server_stands_since = now;
    }

    void next_server(DisconnectReason why) {
        if (server + 1 < server_count) start_server(server + 1);
        else finish(why, false);
    }

    void handle(std::span<const std::uint8_t> d) {
        if (d.empty() || (d[0] & 0x0f) == static_cast<std::uint8_t>(PacketType::Request)) return;
        Header h;
        if (!parse_header(d, h)) return;
        const bool session_packet = h.type == PacketType::Payload;
        if (session_packet && !keyed) return;
        ReplayWindow& window = session_packet ? replay : handshake_replay;
        if (window.seen(h.seq)) return;
        const std::ptrdiff_t n = open_packet(h, d, session_packet ? s2c : token.server_to_client, config.protocol_id, plain);
        if (n < 0) return;
        window.mark(h.seq);
        const std::span<const std::uint8_t> p(plain.data(), static_cast<std::size_t>(n));
        last_receive = now;
        switch (h.type) {
            case PacketType::Denied:
                if (state == ClientState::SendingRequest || state == ClientState::SendingResponse) next_server(DisconnectReason::Denied);
                return;
            case PacketType::Challenge: {
                std::uint64_t value = 0;
                if ((state != ClientState::SendingRequest && state != ClientState::SendingResponse) || p.size() != 8) return;
                wire::Reader(p).u64(value);
                if (keyed && value == challenge) {
                    // the server still holds the challenge this client answered: answer it again instead of waiting for another
                    if (state == ClientState::SendingRequest) {
                        state = ClientState::SendingResponse;
                        response_since = now;
                        last_handshake = now - kHandshakeResend;
                    }
                    return;
                }
                challenge = value;
                c2s = session_key(token.client_to_server, value);
                s2c = session_key(token.server_to_client, value);
                keyed = true;
                replay = ReplayWindow{};
                note_server(0, {});
                state = ClientState::SendingResponse;
                response_since = now;
                last_handshake = now - kHandshakeResend;
                return;
            }
            case PacketType::Payload: {
                // a packet that opens under the keys of the last challenge comes from the server that answered it, also after the client started over with the request
                const bool answered = state == ClientState::SendingRequest && keyed;
                if (state != ClientState::SendingResponse && state != ClientState::Connected && state != ClientState::Disconnecting && !answered) return;
                Control c;
                if (!session->read(h.seq, p, now, c)) return;
                if (h.seq >= newest) note_server(h.seq, c);
                if (c.welcome && (state == ClientState::SendingResponse || answered)) {
                    state = ClientState::Connected;
                    connection_id = c.connection_id;
                    index = c.client_index;
                    OwnedEvent e;
                    e.kind = Event::Kind::Connected;
                    e.client = index;
                    events.push_back(std::move(e));
                }
                if (c.path_challenge) session->queue_path_response(c.challenge);
                if (c.disconnect) finish(c.reason, false, c.game_code, true);
                return;
            }
            default: return;
        }
    }

    void flush(bool force = false) {
        bool keepalive = force || now - session->last_send() >= config.keepalive_ns;
        const std::size_t room = std::clamp(link->max_datagram(servers[server]), kMinDatagram, kMaxDatagram) - kPacketOverhead;
        for (std::size_t k = 0; k < kMaxPacketsPerFlush; ++k) {
            const std::uint64_t seq = send_seq;
            const std::size_t n = session->write(seq, now, std::span<std::uint8_t>(payload.data(), room), keepalive);
            if (n == 0) break;
            ++send_seq;
            const std::size_t bytes = seal_packet(PacketType::Payload, connection_id, seq, c2s, config.protocol_id, std::span<const std::uint8_t>(payload.data(), n), out);
            if (bytes != 0) (void)link->send(servers[server], std::span<const std::uint8_t>(out.data(), bytes));
            keepalive = false;
        }
    }

    void advance(std::int64_t now_ns, bool standing);
    void keep_alive(std::int64_t now_ns) {
        if (state == ClientState::Disconnected || now_ns - owner_now > kStand) return;
        kept_now = std::max(now_ns, now);
        link->exchange();
        advance(kept_now, true);
        link->exchange();
    }
};

Client::Client(Link& link, Config config) : impl_(std::make_unique<Impl>(link, std::move(config))) {}
Client::~Client() = default;

bool Client::connect(std::span<const std::uint8_t> connect_token, std::int64_t now_ns, const Address& server) {
    return connect_with(connect_token, now_ns, server, 0, {});
}

bool Client::connect_with(std::span<const std::uint8_t> connect_token, std::int64_t now_ns, const Address& server,
                          std::uint8_t channel, std::span<const std::uint8_t> first) {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    ConnectToken t;
    if (!parse_connect_token(connect_token, t) || t.protocol_id != m.config.protocol_id) return false;
    auto session = std::make_unique<Session>(m.config, now_ns);
    if (!first.empty() && session->send(channel, first, now_ns) != SendResult::Queued) return false;
    m.token = t;
    m.now = m.owner_now = now_ns;
    m.owner_real = platform::monotonic_ns();
    m.index = 0;
    m.server_count = server.valid() ? 1 : t.server_count;
    if (server.valid()) m.servers[0] = server;
    else m.servers = t.servers;
    m.timeout_ns = static_cast<std::int64_t>(t.timeout_seconds) * kSecond;
    m.token_deadline = now_ns + static_cast<std::int64_t>(t.expire_unix - t.create_unix) * kSecond;
    m.session = std::move(session);
    m.session->set_away(m.away);
    m.send_seq = random_u64() >> 16;  // a token used again never repeats a nonce under its client key
    m.events.clear();
    m.attempt = ConnectAttempt{};
    m.reason = DisconnectReason::None;
    m.close_reason = DisconnectReason::Requested;
    m.last_update = m.kept_now = -1;
    wire::Writer w(m.request);
    w.u8(static_cast<std::uint8_t>(PacketType::Request));
    w.bytes(kProtocolVersion);
    w.u64(t.protocol_id);
    w.u64(t.expire_unix);
    w.u8(t.key_id);
    w.bytes(t.nonce);
    w.bytes(t.sealed);
    m.start_server(0);
    return w.ok();
}

bool Client::queue_first(std::uint8_t channel, std::span<const std::uint8_t> first) {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    if (m.state == ClientState::Disconnected || m.state == ClientState::Disconnecting) return false;
    return m.session->send(channel, first, m.now) == SendResult::Queued;
}

void Client::update(std::int64_t now_ns) {
    JAGE_PROFILE_ZONE("net.client.update", "net");
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    now_ns = std::max(now_ns, m.kept_now);
    m.owner_now = now_ns;
    m.owner_real = platform::monotonic_ns();
    m.advance(now_ns, false);
}

void Client::keep_alive(std::int64_t now_ns) {
    std::lock_guard lock(impl_->mutex);
    impl_->keep_alive(now_ns);
}

void Client::keep_alive() {
    Impl& m = *impl_;
    std::unique_lock lock(m.mutex, std::try_to_lock);
    if (!lock || !m.link->any_thread()) return;  // the owner is here, or his thread alone may use the link
    if (const std::int64_t stood = platform::monotonic_ns() - m.owner_real; stood > kHostStall) m.keep_alive(m.owner_now + stood);
}

void Client::set_away(bool away) {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    if (m.away == away) return;
    m.away = away;
    if (m.session) m.session->set_away(away);
    const bool long_away = !away && platform::continuous_ns() - m.away_since > kSecond;
    if (away) m.away_since = platform::continuous_ns();
    if (m.state != ClientState::Connected && m.state != ClientState::Disconnecting) return;
    if (long_away) m.link->reopen(false);
    for (int i = 0; away && i < kDisconnectRepeats; ++i) m.flush(true);
}

void Client::Impl::advance(std::int64_t now_ns, bool standing) {
    Impl& m = *this;
    m.now = now_ns;
    if (m.state == ClientState::Disconnected) return;
    m.session->set_standing(standing);
    if (m.state == ClientState::SendingRequest || m.state == ClientState::SendingResponse) {
        if (m.last_update < 0) m.server_deadline = now_ns + m.timeout_ns;
        else if (now_ns - m.last_update > kHostStall) {
            m.server_deadline += now_ns - m.last_update;
            m.response_since += now_ns - m.last_update;
        }
    } else if (now_ns - m.last_update > kHostStall) {
        m.last_receive += now_ns - m.last_update - kHostStall;
    }
    m.last_update = now_ns;
    bool link_ended = false;
    const std::uint64_t passed_before = m.link->passed_over();
    for (std::size_t k = 0; k + (m.link->passed_over() - passed_before) < kMaxReceivesPerUpdate && m.state != ClientState::Disconnected; ++k) {
        Address from;
        const std::ptrdiff_t n = m.link->receive(from, m.in);
        if (n == platform::kPassedOver) continue;
        if (n < 0) link_ended = m.link->closed();
        if (n <= 0) break;
        if (!(from == m.servers[m.server]) || static_cast<std::size_t>(n) > kMaxDatagram) continue;
        m.handle(std::span<const std::uint8_t>(m.in.data(), static_cast<std::size_t>(n)));
    }
    switch (m.state) {
        case ClientState::Disconnected: return;
        case ClientState::SendingRequest:
        case ClientState::SendingResponse:
            if (now_ns >= m.token_deadline) { m.finish(DisconnectReason::TokenExpired, false); return; }
            if (link_ended) { m.note_link_end(); m.finish(DisconnectReason::ConnectFailed, false); return; }  // the session under the handshake is gone: no server of the token can answer over it
            if (now_ns >= m.server_deadline) { m.next_server(DisconnectReason::ConnectFailed); return; }
            // a challenge without a welcome for a second (a stale one from an earlier connect) starts over with the request
            if (m.state == ClientState::SendingResponse && now_ns - m.response_since > kSecond) {
                m.state = ClientState::SendingRequest;
                m.handshake_replay = ReplayWindow{};  // a server that forgot the challenge answers from a new random sequence
            }
            if (now_ns - m.last_handshake >= kHandshakeResend) {
                m.last_handshake = now_ns;
                if (m.state == ClientState::SendingRequest) {
                    m.note_handshake_send(m.link->send(m.servers[m.server], m.request));
                } else {
                    std::uint8_t c[8];
                    wire::store_le64(c, m.challenge);
                    m.note_handshake_send(m.send_sealed(PacketType::Response, std::span<const std::uint8_t>(c, 8)));
                }
            }
            return;
        case ClientState::Connected:
        case ClientState::Disconnecting:
            if (now_ns - m.last_receive > (m.server_away ? std::max(m.timeout_ns, kAway) : m.timeout_ns)) { m.finish(DisconnectReason::Timeout, true); return; }
            m.session->update(now_ns);
            if (m.state == ClientState::Disconnecting && (m.session->reliable_idle() || now_ns >= m.disconnect_deadline)) {
                m.finish(m.close_reason, true);
                return;
            }
            m.flush();
            if (m.session->must_close() || m.session->violations() > kMaxViolations || m.session->pending_receive_bytes() > m.config.max_pending_receive_bytes) m.finish(DisconnectReason::ProtocolError, true);
            core::counter("net.client.rtt_us", "net", static_cast<std::int64_t>(m.session->stats(now_ns).rtt_ms * 1000));
            return;
    }
}

bool Client::poll(Event& out) {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    if (!m.events.empty()) {
        m.current = std::move(m.events.front());
        m.events.pop_front();
        fill(out, m.current);
        return true;
    }
    std::uint8_t channel = 0;
    std::span<const std::uint8_t> data;
    if (m.session && (m.state == ClientState::Connected || m.state == ClientState::Disconnecting) && m.session->poll(channel, data)) {
        // a copy: what the keep-alive thread receives may move the queue's bytes
        m.current.kind = Event::Kind::Message;
        m.current.client = m.index;
        m.current.channel = channel;
        m.current.data.assign(data.begin(), data.end());
        m.current.reason = DisconnectReason::None;
        m.current.game_code = 0;
        m.current.client_id = 0;
        m.current.by_peer = false;
        fill(out, m.current);
        return true;
    }
    return false;
}

SendResult Client::send(std::uint8_t channel, std::span<const std::uint8_t> message) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->state != ClientState::Connected) return SendResult::NotConnected;
    return impl_->session->send(channel, message, impl_->now);
}

void Client::disconnect(DisconnectReason reason) {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    m.close_reason = reason == DisconnectReason::None || reason > kLastWireReason ? DisconnectReason::Requested : reason;
    if (m.state == ClientState::Connected) {
        m.state = ClientState::Disconnecting;
        m.disconnect_deadline = m.now + std::min(m.timeout_ns, kDisconnectGrace);
    } else if (m.state == ClientState::SendingRequest || m.state == ClientState::SendingResponse) {
        m.finish(m.close_reason, false);
    }
}

void Client::close_now() {
    Impl& m = *impl_;
    std::lock_guard lock(m.mutex);
    if (m.state != ClientState::Disconnected) m.finish(DisconnectReason::Requested, true);
}

ClientState Client::state() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}
std::int64_t Client::server_stood_ns() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->state == ClientState::Connected && impl_->server_stands_since >= 0 ? impl_->now - impl_->server_stands_since : -1;
}
DisconnectReason Client::last_reason() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->reason;
}
ClientIndex Client::client_index() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->index;
}
Address Client::server_address() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->server_count != 0 ? impl_->servers[impl_->server] : Address{};
}
ConnectionStats Client::connection_stats() const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->session) return {};
    auto stats = impl_->session->stats(impl_->now);
    stats.relay = impl_->link->quality(server_address());
    return stats;
}
std::size_t Client::send_budget() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->session ? impl_->session->send_budget(impl_->now) : 0;
}
const ConnectAttempt& Client::connect_attempt() const noexcept JAGE_LIFETIMEBOUND {
    std::lock_guard lock(impl_->mutex);
    impl_->owner_attempt = impl_->attempt;
    return impl_->owner_attempt;
}
void Client::rebind(Link& link) {
    std::lock_guard lock(impl_->mutex);
    impl_->link = &link;
}

ConnectAttempt::Cause ConnectAttempt::cause() const noexcept {
    if (failed != 0 && failure.kind == platform::SendFailureKind::Unreachable) return Cause::Unreachable;
    if (sent == 0) return failed == 0 && failure.text.empty() ? Cause::None : Cause::LocalSend;
    return Cause::Silent;
}

std::string_view connect_cause_name(ConnectAttempt::Cause c) noexcept {
    switch (c) {
        case ConnectAttempt::Cause::None: return "none";
        case ConnectAttempt::Cause::LocalSend: return "local-send";
        case ConnectAttempt::Cause::Unreachable: return "unreachable";
        case ConnectAttempt::Cause::Silent: return "silent";
    }
    return "none";
}

std::string connect_attempt_text(const ConnectAttempt& a) {
    const std::string why = a.failure.text.empty() ? std::string("the link refused it without naming why")
                                                   : std::string(a.failure.text) + " (" + std::string(platform::send_failure_kind_name(a.failure.kind)) + ")";
    switch (a.cause()) {
        case ConnectAttempt::Cause::None: return {};
        case ConnectAttempt::Cause::LocalSend:
            if (a.failed == 0) return "no connection request of this client left this machine: its link ended before the first with " + why + "; the token and the server were never reached";
            return "no connection request of this client left this machine: its " + std::to_string(a.failed) + " sends to " + to_string(a.failed_to) + " failed here, the latest with " + why +
                   "; the token and the server were never reached";
        case ConnectAttempt::Cause::Unreachable:
            return "the server " + to_string(a.failed_to) + " is unreachable: " + why + "; " + std::to_string(a.sent) + " of the client's " + std::to_string(a.sent + a.failed) +
                   " handshake datagrams left this machine";
        case ConnectAttempt::Cause::Silent: break;
    }
    std::string text = std::to_string(a.sent) + " handshake datagrams of this client left this machine for " + to_string(a.sent_to);
    if (a.failed != 0) text += "; " + std::to_string(a.failed) + " more failed on this machine, the latest with " + why;
    else if (!a.failure.text.empty()) text += "; then the link ended: " + a.failure.text;
    return text;
}

bool query_server_stats(const Address& server, const Key& key, std::uint8_t key_id, std::string& json, int timeout_ms) {
    platform::SocketAddress target, bind;
    if (!server.to(target)) return false;
    bind.v6 = target.v6;
    platform::UdpSocket s;
    if (!s.open(bind)) return false;
    std::array<std::uint8_t, kMaxDatagram> query{};
    wire::Writer w(query);
    w.u8(kStatsPrefix);
    w.u64(wall_unix());
    w.u64(random_u64());
    w.u8(key_id);
    const Mac mac = hmac_sha256(key, std::span<const std::uint8_t>(query.data() + 1, 17));
    w.bytes(mac);
    if (!s.send_to(target, query)) return false;
    const std::int64_t deadline = platform::monotonic_ns() + std::int64_t{timeout_ms} * 1'000'000;
    std::array<std::uint8_t, kDatagramBuffer> reply{};
    while (platform::monotonic_ns() < deadline) {
        if (!s.wait(20)) continue;
        platform::SocketAddress from;
        const std::ptrdiff_t n = s.recv_from(from, reply);
        if (n < 2 || !(from == target) || reply[0] != kStatsPrefix) continue;
        json.assign(reinterpret_cast<const char*>(reply.data() + 1), static_cast<std::size_t>(n - 1));
        return true;
    }
    return false;
}

}  // namespace jage::net
