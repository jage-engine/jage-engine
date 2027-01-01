// The replication functions of the script ABI (manual 22 and 26): what the C# surface's networked worlds call.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"
#include "jage/streaming/streamed_world.hpp"

namespace jage::replication {
namespace {

// The process's loopback hub: shared with Session so in-process servers and clients meet without UDP sockets.
net::LoopbackHub& hub() { return detail::process_loopback_hub(); }
constexpr std::uint64_t kLoopbackBase = 1'000'000;
std::uint64_t next_client_loopback_id() noexcept { return detail::next_client_loopback_id(); }

// the servers of this process that listen on a UDP port: a client here connecting to that port takes the in-process link
std::map<std::uint16_t, std::uint64_t>& udp_servers() {
    static std::map<std::uint16_t, std::uint64_t> m;
    return m;
}
std::map<std::string, std::uint64_t, std::less<>>& loopback_names() {
    static std::map<std::string, std::uint64_t, std::less<>> m;
    return m;
}
bool is_this_host(const net::Address& a) {
    if (a.kind == net::Address::Kind::IPv4) return a.bytes[0] == 127 || (a.bytes[0] == 0 && a.bytes[1] == 0 && a.bytes[2] == 0 && a.bytes[3] == 0);
    if (a.kind == net::Address::Kind::IPv6) { for (int i = 0; i < 15; ++i) if (a.bytes[static_cast<std::size_t>(i)] != 0) return false; return a.bytes[15] <= 1; }
    return false;
}

struct Bound {
    std::uint64_t session = 0;
    JageSim* sim = nullptr;
};
std::mutex& bound_mutex() {
    static std::mutex& m = *new std::mutex();  // never destroyed: the session registry is not either
    return m;
}
std::unordered_map<JageSim*, std::uint64_t>& bound() {
    static auto* b = new std::unordered_map<JageSim*, std::uint64_t>();
    return *b;
}
// The C# worlds' clock: monotonic until a net_update names a time, then it moves as those times move (one stepper per process);
// a named time below the newest starts a new base, so the clock goes on from its reading at the new times' pace and never runs back.
constexpr std::uint32_t kStepBackRun = 16;  // named times after a step back in which a second stepper shows
struct NetClock {
    std::mutex mutex;
    detail::NetworkClockState s;
};
NetClock& net_clock() {
    static NetClock& c = *new NetClock();  // never destroyed: the session registry is not either
    return c;
}
std::int64_t net_now() {
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    if (c.s.stepped) return c.s.base + (c.s.last - c.s.first);
    const std::int64_t host = scripting::host_clock();
    if (host >= 0) return c.s.unstepped_read = host;
    if (c.s.connect_anchored) return c.s.unstepped_read;
    const std::int64_t t = platform::monotonic_ns();
    c.s.unstepped_read = t;
    return t;
}
bool net_clock_runs() {
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    return !c.s.stepped && scripting::host_clock() < 0;
}
// a player hosts from this process: it has a window, and it is no dedicated server
bool player_process() { return platform::process_role() != platform::ProcessRole::Server && platform::has_display() && !platform::batch_mode(); }
bool anchor_unstepped_clock() {  // true when this call set the anchor, for a caller that takes it back
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    if (c.s.stepped || scripting::host_clock() >= 0 || c.s.connect_anchored) return false;
    c.s.unstepped_read = platform::monotonic_ns();
    return c.s.connect_anchored = true;
}
void release_connect_anchor() {
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    c.s.connect_anchored = false;
}
void second_stepper_warning(std::int64_t from, std::int64_t to) {
    core::emit(core::Severity::Warning, "replication", "the network clock has a second stepper: it was stepped back from " + std::to_string(from) + " ns to " + std::to_string(to) +
                                                          " ns while another caller's times went on, and each step back starts a new base; the process takes one stepper (manual 27), and its next step backs are counted");
}
void net_step_to(std::int64_t t) {
    NetClock& c = net_clock();
    enum class Say { Nothing, Back, Second } say = Say::Nothing;
    std::int64_t back_from = 0, back_to = t, reading = 0;
    std::uint64_t unsaid = 0;
    {
        std::lock_guard lock(c.mutex);
        detail::NetworkClockState& s = c.s;
        if (!s.stepped) {
            const std::int64_t prior = s.unstepped_read;
            s = {};
            s.stepped = true;
            s.base = prior > 0 ? prior : platform::monotonic_ns();
            s.first = s.last = s.prev = t;
            s.since = kStepBackRun;
        } else if (t < s.last) {
            back_from = s.last;
            // the other caller's line again: right after a jump, a time just above the one before the jump
            const bool returned = s.forward && s.top_before > 0 && t > s.prev && t - s.prev <= (back_from - t) / 2 && (back_from - s.prev) / 2 > s.top_before;
            reading = s.base + (s.last - s.first);
            s.base = reading;
            s.first = s.last = t;
            if (s.warned) ++s.repeats;
            else if (returned) { say = Say::Second; s.warned = true; }
            else if (s.since < kStepBackRun) ++s.unsaid;
            else { say = Say::Back; unsaid = s.unsaid; s.unsaid = 0; }
            s.from = back_from;
            s.prev = t;
            s.top = s.top_before = 0;
            s.forward = false;
            s.since = 0;
        } else if (t > s.last) {
            const std::int64_t step = t - s.last;
            // the times come back just past where they went back from, from well below it in one step
            const bool resumed = s.since < kStepBackRun && s.last < s.from && t > s.from && t - s.from <= (s.from - s.last) / 2 && (s.from - s.last) / 2 > s.top;
            if (resumed && !s.warned) { say = Say::Second; s.warned = true; back_from = s.from; back_to = s.last; }
            s.top_before = s.top;
            s.top = std::max(s.top, step);
            s.forward = true;
            s.since = std::min(s.since + 1, kStepBackRun);
            s.prev = s.last;
            s.last = t;
        } else {
            s.since = std::min(s.since + 1, kStepBackRun);
        }
    }
    if (say == Say::Back)
        core::emit(core::Severity::Info, "replication", "the network clock was stepped back from " + std::to_string(back_from) + " ns to " + std::to_string(t) + " ns: it goes on from its reading " + std::to_string(reading) + " ns at the pace of the new times" +
                                                       (unsaid != 0 ? " (" + std::to_string(unsaid) + " step backs before it came within 16 named times of the one before and went without a line)" : std::string()));
    else if (say == Say::Second)
        second_stepper_warning(back_from, back_to);
}
// the step backs counted without a line, named once the last networked world of the process has gone
void net_clock_worlds_gone() {
    NetClock& c = net_clock();
    std::uint64_t counted = 0, unsaid = 0;
    {
        std::lock_guard lock(c.mutex);
        counted = c.s.repeats;
        unsaid = c.s.unsaid;
        c.s.repeats = c.s.unsaid = 0;
        c.s.warned = false;
        c.s.unstepped_read = 0;
        c.s.connect_anchored = false;
    }
    if (counted != 0) core::emit(core::Severity::Info, "replication", "the network clock took " + std::to_string(counted) + " further step backs from its second stepper");
    if (unsaid != 0) core::emit(core::Severity::Info, "replication", "the network clock took " + std::to_string(unsaid) + " further step backs, each within 16 named times of the one before");
}

// a world on the real clock (its peer in another process) reads its own clock; the rest the network clock
std::int64_t session_now(const Session& s) { return s.options().real_clock_beyond_process ? s.now() : net_now(); }
void flush_simulated_links(const std::vector<Session*>& list) {
    for (Session* s : list)
        if (net::SimulatedLink* sim = s->simulated_link()) sim->flush();
}
void update_net_sessions() {
    const std::vector<Session*> list = sessions();
    const bool has_sim = detail::active_simulated_links() != 0;
    if (has_sim) flush_simulated_links(list);
    for (Session* s : list) {
        s->update(session_now(*s));
        if (has_sim || detail::active_simulated_links() != 0) flush_simulated_links(list);
    }
}

std::uint64_t& last_loopback_server() {
    static std::uint64_t id = 0;
    return id;
}

std::string_view text(const char* p, std::uint32_t n) { return p != nullptr ? std::string_view(p, n) : std::string_view(); }
Session* session(JageWorld* w) { return w != nullptr ? session_of(scripting::world_of(w)) : nullptr; }

std::uint32_t write_text(const std::string& s, scripting::TextOutput out) { return out.copy(s); }

std::uint32_t write_text(const std::string& s, char* out, std::uint32_t capacity) {
    if (out != nullptr && capacity != 0) std::memcpy(out, s.data(), std::min<std::size_t>(s.size(), capacity));
    return static_cast<std::uint32_t>(s.size());
}

// "udp://host:port", "host:port" or "loopback[:session|name]"
bool endpoint(std::string_view e, bool& loopback, std::uint64_t& loopback_session, std::string_view& loopback_tag, net::Address& address) {
    loopback = e.starts_with("loopback");
    loopback_tag = {};
    if (loopback) {
        loopback_session = 0;
        if (e.size() > 9 && e[8] == ':') {
            const std::string_view suffix = e.substr(9);
            bool all_digits = !suffix.empty();
            for (const char ch : suffix)
                if (ch < '0' || ch > '9') all_digits = false;
            if (all_digits) loopback_session = std::strtoull(std::string(suffix).c_str(), nullptr, 10);
            else loopback_tag = suffix;
        }
        return true;
    }
    if (e.starts_with("udp://")) e.remove_prefix(6);
    return net::parse_address(e, address);
}

std::uint64_t resolve_loopback_server(std::uint64_t which, std::string_view tag) {
    if (which != 0) return which;
    if (!tag.empty()) {
        std::lock_guard lock(bound_mutex());
        if (const auto it = loopback_names().find(tag); it != loopback_names().end()) return it->second;
        return 0;
    }
    return last_loopback_server();
}

// The connect token of a client of this process for `server` at `to`: a LAN host admits the ones it issues alone.
std::array<std::uint8_t, net::kConnectTokenBytes> token_here(Session* server, std::uint64_t client_id, const net::Address& to, std::uint64_t protocol_id) {
    if (server != nullptr && server->lan() != nullptr) return server->lan()->token(to);
    return local_token(client_id, std::span<const net::Address>(&to, 1), protocol_id);
}

JageSim* net_world_create(std::uint32_t role, const char* name, std::uint32_t length, std::uint32_t hz) {
    if (role < 1 || role > 3) return nullptr;
    SessionOptions o;
    o.role = static_cast<NetRole>(role);
    o.name = std::string(text(name, length));
    o.hz = hz == 0 ? 30 : hz;
    o.clock = [] { return net_now(); };
    o.real_clock_beyond_process = true;
    o.clock_runs = &net_clock_runs;
    o.answer_while_standing = o.role == NetRole::Server && player_process();
    // a dedicated server admits the account service's tokens: its key from the environment (chapter 33), never a command line
    if (o.role == NetRole::Server) {
        net::TokenKey key;
        std::string error;
        const EnvironmentKey read = environment_token_key(key, error);
        if (read == EnvironmentKey::Read) o.token_keys.push_back(key);
        else if (read == EnvironmentKey::Invalid) core::emit(core::Severity::Error, "replication", error + ": server " + o.name + " admits no account tokens");
        // the codes and builds jage serve admits beside its own (--accept-code, --accept-build), the same for every server world of the process
        o.server.accept = serve_accept();
    }
    const std::uint64_t id = register_session(std::make_unique<Session>(std::move(o)));
    Session* s = find_session(id);
    if (s == nullptr) return nullptr;
    JageSim* sim = scripting::bind(s->simulation());
    std::lock_guard lock(bound_mutex());
    bound()[sim] = id;
    return sim;
}

void net_world_destroy(JageSim* sim) {
    std::uint64_t id = 0;
    {
        std::lock_guard lock(bound_mutex());
        const auto it = bound().find(sim);
        if (it == bound().end()) return;
        id = it->second;
        bound().erase(it);
    }
    scripting::unbind(sim);
    {
        std::lock_guard lock(bound_mutex());
        for (auto it = loopback_names().begin(); it != loopback_names().end();)
            it = it->second == id ? loopback_names().erase(it) : std::next(it);
        for (auto it = udp_servers().begin(); it != udp_servers().end();)
            it = it->second == id ? udp_servers().erase(it) : std::next(it);
    }
    if (last_loopback_server() == id) last_loopback_server() = 0;
    (void)destroy_session(id);
    bool last = false;
    {
        std::lock_guard lock(bound_mutex());
        last = bound().empty();
    }
    if (last) net_clock_worlds_gone();
}

std::uint32_t net_world_role(JageWorld* w) {
    const Session* s = session(w);
    if (s != nullptr) return static_cast<std::uint32_t>(s->role());
    return w != nullptr ? static_cast<std::uint32_t>(role_of(scripting::world_of(w))) : 0;
}

std::uint32_t net_listen(JageWorld* w, const char* e, std::uint32_t n) {
    Session* s = session(w);
    if (s == nullptr || s->role() != NetRole::Server) return 0;
    bool loop = false;
    std::uint64_t which = 0;
    std::string_view tag;
    net::Address a;
    if (!endpoint(text(e, n), loop, which, tag, a)) return 0;
    if (loop) {
        if (!tag.empty()) {
            std::uint64_t holder = 0;
            {
                std::lock_guard lock(bound_mutex());
                if (const auto it = loopback_names().find(tag); it != loopback_names().end()) holder = it->second;
            }
            if (holder != 0 && holder != s->id() && find_session(holder) != nullptr) {
                core::emit(core::Severity::Error, "replication", "listen of " + s->name() + " refused: loopback name " + std::string(tag) + " is already in use");
                return 0;
            }
        }
        if (!s->listen_loopback(hub(), kLoopbackBase + s->id())) return 0;
        last_loopback_server() = s->id();
        if (!tag.empty()) {
            std::lock_guard lock(bound_mutex());
            loopback_names()[std::string(tag)] = s->id();
        }
        return 1;
    }
    std::string error;
    if (!s->listen(a, error)) {
        core::emit(core::Severity::Error, "net", "listen: " + error);
        return 0;
    }
    // clients in this process reach it in process via the loopback twin Session::listen_udp attached
    const std::uint16_t port = s->listen_address().port;
    if (s->in_process_address().valid()) {
        std::lock_guard lock(bound_mutex());
        udp_servers()[port] = s->id();
    }
    return port;
}

std::int32_t net_connect(JageWorld* w, const char* e, std::uint32_t n) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->client()->clear_version_refusal();
    if (std::string why; !s->may_connect(why)) {
        core::emit(core::Severity::Error, "replication", "the connect of " + s->name() + " was refused: " + why);
        return 0;
    }
    bool loop = false;
    std::uint64_t which = 0;
    std::string_view tag;
    net::Address a;
    const auto refused = [&](const std::string& why) {
        core::emit(core::Severity::Error, "replication", "the connect of " + s->name() + " was refused: " + why);
        return 0;
    };
    if (jage::net::is_web_endpoint(text(e, n))) return refused("a web endpoint takes a connect token of the server's account service");
    if (!endpoint(text(e, n), loop, which, tag, a)) return 0;
    const std::uint64_t client_id = net::random_u64() >> 1;
    if (loop) {
        const std::uint64_t server = resolve_loopback_server(which, tag);
        if (server == 0) return !tag.empty() ? refused("no in-process server listens as " + std::string(tag)) : 0;
        if (std::string why; !s->read_pending_close(why)) return refused(why);
        anchor_unstepped_clock();
        const net::Address to = net::Address::local(kLoopbackBase + server);
        const auto token = token_here(find_session(server), client_id, to, s->options().protocol_id);
        return s->connect(token, std::make_unique<net::LoopbackLink>(hub(), next_client_loopback_id())) ? 1 : 0;
    }
    std::uint64_t local_udp_server = 0;
    if (is_this_host(a)) {
        std::lock_guard lock(bound_mutex());
        if (const auto here = udp_servers().find(a.port); here != udp_servers().end()) local_udp_server = here->second;
    }
    if (local_udp_server != 0) {
        if (Session* server = find_session(local_udp_server); server != nullptr && server->role() == NetRole::Server) {
            if (std::string why; !s->read_pending_close(why)) return refused(why);
            anchor_unstepped_clock();
            const net::Address to = server->in_process_address();
            if (to.valid()) {
                const auto token = token_here(server, client_id, to, s->options().protocol_id);
                return s->connect(token, std::make_unique<net::LoopbackLink>(hub(), next_client_loopback_id())) ? 1 : 0;
            }
        }
        std::lock_guard lock(bound_mutex());
        udp_servers().erase(a.port);
    }
    const auto token = local_token(client_id, std::span<const net::Address>(&a, 1), s->options().protocol_id);
    std::string error;
    if (s->connect_udp(token, error)) return 1;
    return refused(error);
}

net::RelayLink* relay(JageWorld* world) {
    auto* s = session(world);
    return s ? s->relay() : nullptr;
}

std::int32_t net_relay_listen(JageWorld* w, std::uint64_t self) {
    auto* s = session(w);
    return s && s->listen_relay(self);
}

std::int32_t net_relay_grant(JageWorld* w, std::uint64_t peer, std::uint8_t* token, std::uint32_t size) {
    auto* s = session(w);
    return s && token && size == net::kConnectTokenBytes && s->grant_relay(peer, std::span<std::uint8_t, net::kConnectTokenBytes>(token, size));
}

std::int32_t net_relay_connect(JageWorld* w, std::uint64_t self, std::uint64_t owner, const std::uint8_t* token, std::uint32_t size) {
    auto* s = session(w);
    return s && token && size == net::kConnectTokenBytes && s->connect_relay(self, owner, {token, size});
}

std::int32_t net_relay_feed(JageWorld* w, std::uint64_t peer, const std::uint8_t* bytes, std::uint32_t size) {
    auto* link = relay(w);
    return link && bytes && link->feed(peer, {bytes, size});
}

std::uint32_t net_relay_take(JageWorld* w, std::uint64_t* peer, std::uint8_t* bytes, std::uint32_t size) {
    auto* link = relay(w);
    return link && bytes && peer ? link->take(*peer, {bytes, size}) : 0;
}

std::int32_t net_relay_quality(JageWorld* w, std::uint64_t peer, std::int32_t ping, std::int32_t loss, std::uint32_t pop) {
    auto* link = relay(w);
    return link && link->measure(peer, {ping, loss, pop});
}

std::uint32_t net_relay_udp(JageWorld* w, const char* endpoint, std::uint32_t size) {
    auto* s = session(w);
    if (!s || !s->relay() || !endpoint || !size || size > 64) return 0;
    const std::string_view text(endpoint, size);
    net::Address address;
    if (text.find_first_not_of("0123456789.abcdefABCDEF:[]") != text.npos ||
        (!text.starts_with('[') && text.find_first_not_of("0123456789.:") != text.npos) ||
        !net::parse_address(text, address) || net::to_string(address) != text) return 0;
    return s->relay()->open_udp(address, s->transport_server() != nullptr);
}

std::int32_t net_relay_route(JageWorld* w, std::uint64_t peer) {
    auto* s = session(w);
    if (!s || !s->relay() || !s->relay()->admitted(peer)) return 0;
    if (s->transport_client() && s->transport_client()->state() == net::ClientState::Disconnected) return 0;
    return s->relay()->direct(net::RelayLink::address(peer)) ? 2 : 1;
}

std::int32_t net_relay_exchange(JageWorld* w, JageRelayReceiveFn receive, JageRelaySendFn send, void* context) {
    auto* s = session(w);
    return s && (receive == nullptr) == (send == nullptr) && s->set_relay_exchange({receive, send, context});
}

void net_relay_revoke(JageWorld* w, std::uint64_t peer) {
    if (auto* s = session(w)) s->revoke_relay(peer);
}

std::int32_t net_connect_endpoint(JageWorld* w, const char* e, std::uint32_t length, const std::uint8_t* token, std::uint32_t n) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->client()->clear_version_refusal();
    if (token == nullptr || n != net::kConnectTokenBytes) return 0;
    std::string error;
    const std::span<const std::uint8_t> ticket(token, n);
    if (!s->may_connect(error)) {
        core::emit(core::Severity::Error, "replication", "the connect of " + s->name() + " was refused: " + error);
        return 0;
    }
    const bool web = jage::net::is_web_endpoint(text(e, length));
    const bool anchored = !web && s->targets_in_process_server(ticket) && anchor_unstepped_clock();
    if (web ? s->connect_web(text(e, length), ticket, error) : s->connect_udp(ticket, error)) return 1;
    if (anchored) release_connect_anchor();
    core::emit(core::Severity::Error, "replication", "the connect of " + s->name() + " was refused: " + error);
    return 0;
}
std::int32_t net_connect_token(JageWorld* w, const std::uint8_t* token, std::uint32_t n) { return net_connect_endpoint(w, nullptr, 0, token, n); }

std::int32_t net_issue_token(const char* e, std::uint32_t n, const std::uint64_t* claims, std::uint32_t expire_seconds, const std::uint8_t* key, std::uint32_t key_id, std::uint8_t* out,
                             std::uint32_t capacity) {
    if (claims == nullptr || out == nullptr || capacity < net::kConnectTokenBytes) return 0;
    bool loop = false;
    std::uint64_t which = 0;
    std::string_view tag;
    net::Address a;
    std::string error;
    net::TokenKey k;
    if (key != nullptr) {
        if (key_id >= kLocalKeyId) error = "the key id is not from 0 to 254";
        std::copy(key, key + k.key.size(), k.key.begin());
        k.id = static_cast<std::uint8_t>(key_id);
    } else if (const EnvironmentKey read = environment_token_key(k, error); read == EnvironmentKey::Unset) {
        error = "this process holds no token key (JAGE_TOKEN_KEY is not set)";
    }
    if (error.empty() && (!endpoint(text(e, n), loop, which, tag, a) || loop)) error = "the endpoint is no udp://host:port";
    const NetTicket ticket{claims[0], claims[1], static_cast<std::uint32_t>(claims[2])};
    if (error.empty() && issue_ticket(k, a, ticket, expire_seconds == 0 ? 300 : expire_seconds, std::span<std::uint8_t, net::kConnectTokenBytes>(out, net::kConnectTokenBytes), error)) return 1;
    core::emit(core::Severity::Error, "replication", "no connect token issued: " + error);
    return 0;
}

std::int32_t net_switch_server_from(JageWorld* w, const std::uint8_t* token, std::uint32_t n, std::uint32_t from) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->client()->clear_version_refusal();
    // the next server's endpoint may stand behind the token, as ZoneHandover carries both
    if (token == nullptr || n < net::kConnectTokenBytes) return 0;
    const std::span<const std::uint8_t> bytes(token, net::kConnectTokenBytes);
    const std::string_view to(reinterpret_cast<const char*>(token) + net::kConnectTokenBytes, n - net::kConnectTokenBytes);
    const bool anchored = !jage::net::is_web_endpoint(to) && s->targets_in_process_server(bytes) && anchor_unstepped_clock();
    std::string error;
    if (s->switch_server(to, bytes, error, NetTick{from})) return 1;
    if (anchored) release_connect_anchor();
    core::emit(core::Severity::Error, "replication", "the switch of " + s->name() + " was refused: " + error);
    return 0;
}
std::int32_t net_switch_server(JageWorld* w, const std::uint8_t* token, std::uint32_t n) { return net_switch_server_from(w, token, n, 0); }

void net_disconnect(JageWorld* w) {
    if (Session* s = session(w)) s->disconnect();
}

bool unpack_sim_profile(const double* raw, net::SimProfile& out, std::string& error) {
    if (raw == nullptr) {
        error = "profile pointer is null";
        return false;
    }
    for (int i = 0; i < 10; ++i) {
        if (!std::isfinite(raw[i]) || raw[i] < 0.0) {
            error = "profile values must be finite and non-negative";
            return false;
        }
    }
    if (raw[2] > 1.0 || raw[3] > 1.0 || raw[5] > 1.0 || raw[6] > 1.0) {
        error = "profile probabilities must lie in [0, 1]";
        return false;
    }
    if (raw[0] > 60000.0 || raw[1] > 60000.0 || raw[7] > 60000.0) {
        error = "profile latency, jitter and reorder_ms must be at most 60000 ms";
        return false;
    }
    if (raw[4] > 1.0e6) {
        error = "profile burst_length must be at most 1e6";
        return false;
    }
    if (raw[8] > 0.0 && (raw[8] < 1.0 || raw[8] > 1.0e9)) {
        error = "profile bandwidth_kbps must be 0 or in [1, 1e9]";
        return false;
    }
    out = net::SimProfile{};
    out.latency_ms = raw[0];
    out.jitter_ms = raw[1];
    out.loss = raw[2];
    out.burst_loss = raw[3];
    out.burst_length = raw[4] > 0.0 ? raw[4] : 4.0;
    out.duplicate = raw[5];
    out.reorder = raw[6];
    out.reorder_ms = raw[7] > 0.0 ? raw[7] : (raw[6] > 0.0 ? 20.0 : 0.0);
    out.bandwidth_kbps = raw[8];
    const double q = raw[9] > 0.0 ? std::min(raw[9], static_cast<double>(std::numeric_limits<std::uint32_t>::max())) : static_cast<double>(64 * 1024);
    out.queue_bytes = static_cast<std::uint32_t>(q);
    return true;
}

std::int32_t net_connect_simulated(JageWorld* w, const char* e, std::uint32_t n, const double* outgoing, const double* incoming, std::uint64_t seed) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->client()->clear_version_refusal();
    const auto refused = [&](const std::string& why) {
        core::emit(core::Severity::Error, "replication", "the simulated connect of " + s->name() + " was refused: " + why);
        return 0;
    };
    if (std::string why; !s->may_connect(why)) return refused(why);
    net::SimProfile up, down;
    if (std::string why; !unpack_sim_profile(outgoing, up, why)) return refused(why);
    if (incoming != nullptr) {
        if (std::string why; !unpack_sim_profile(incoming, down, why)) return refused(why);
    } else {
        down = up;
    }
    bool loop = false;
    std::uint64_t which = 0;
    std::string_view tag;
    net::Address a;
    if (!endpoint(text(e, n), loop, which, tag, a)) return refused("invalid endpoint");
    Session* target_server = nullptr;
    net::Address to;
    if (loop) {
        const std::uint64_t server_id = resolve_loopback_server(which, tag);
        target_server = server_id != 0 ? find_session(server_id) : nullptr;
        if (target_server == nullptr || target_server->role() != NetRole::Server)
            return refused(!tag.empty() ? "no in-process server listens as " + std::string(tag) : "no in-process loopback server for endpoint");
        to = net::Address::local(kLoopbackBase + server_id);
    } else if (is_this_host(a)) {
        std::uint64_t local_udp_server = 0;
        {
            std::lock_guard lock(bound_mutex());
            if (const auto here = udp_servers().find(a.port); here != udp_servers().end()) local_udp_server = here->second;
        }
        if (local_udp_server == 0) return refused("a simulated link requires an in-process server");
        target_server = find_session(local_udp_server);
        if (target_server == nullptr || target_server->role() != NetRole::Server) {
            std::lock_guard lock(bound_mutex());
            udp_servers().erase(a.port);
            return refused("no in-process server on that port");
        }
        to = target_server->in_process_address();
        if (!to.valid()) return refused("no in-process server on that port");
    } else {
        return refused("a simulated link requires an in-process server");
    }
    if (std::string why; !s->read_pending_close(why)) return refused(why);
    anchor_unstepped_clock();
    const std::uint64_t ordinal = detail::next_simulated_ordinal(*target_server);
    const std::uint64_t client_id = (core::Rng::stream(seed, "net.sim.client", ordinal).next_u64() >> 1) | 1ull;
    const auto token = token_here(target_server, client_id, to, s->options().protocol_id);
    auto inner = std::make_unique<net::LoopbackLink>(hub(), next_client_loopback_id());
    return s->connect_simulated(token, std::move(inner), up, down, seed) ? 1 : 0;
}

std::int32_t net_connect_token_simulated(JageWorld* w, const std::uint8_t* token, std::uint32_t n, std::uint32_t switching, std::uint32_t from, const double* outgoing, const double* incoming,
                                         std::uint64_t seed) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->client()->clear_version_refusal();
    if (token == nullptr || n != net::kConnectTokenBytes) return 0;
    net::SimPath path;
    path.seed = seed;
    std::string error;
    const std::span<const std::uint8_t> bytes(token, n);
    const bool read = unpack_sim_profile(outgoing, path.outgoing, error) && unpack_sim_profile(incoming != nullptr ? incoming : outgoing, path.incoming, error);
    const bool anchored = read && s->targets_in_process_server(bytes) && anchor_unstepped_clock();
    if (read && (switching != 0 ? s->switch_server(bytes, error, NetTick{from}, &path) : s->connect_udp(bytes, error, &path))) return 1;
    if (anchored) release_connect_anchor();
    core::emit(core::Severity::Error, "replication", "the simulated " + std::string(switching != 0 ? "switch" : "connect") + " of " + s->name() + " was refused: " + error);
    return 0;
}

std::int32_t net_simulated_link_profile(JageWorld* w, const double* outgoing, const double* incoming) {
    Session* s = session(w);
    if (s == nullptr || s->simulated_link() == nullptr) return 0;
    net::SimProfile up, down;
    std::string why;
    if (!unpack_sim_profile(outgoing, up, why)) {
        core::emit(core::Severity::Error, "replication", "simulated link profile refused: " + why);
        return 0;
    }
    if (incoming != nullptr) {
        if (!unpack_sim_profile(incoming, down, why)) {
            core::emit(core::Severity::Error, "replication", "simulated link profile refused: " + why);
            return 0;
        }
    } else {
        down = up;
    }
    return s->set_simulated_profile(up, down) ? 1 : 0;
}

std::int32_t net_simulated_link_stats(JageWorld* w, std::uint64_t* outgoing, std::uint64_t* incoming) {
    Session* s = session(w);
    const net::SimulatedLink* sim = s != nullptr ? s->simulated_link() : nullptr;
    if (sim == nullptr) return 0;
    const auto copy = [](const net::SimStats& st, std::uint64_t* dst) {
        if (dst == nullptr) return;
        dst[0] = st.sent;
        dst[1] = st.delivered;
        dst[2] = st.lost;
        dst[3] = st.burst_lost;
        dst[4] = st.duplicated;
        dst[5] = st.reordered;
        dst[6] = st.queue_dropped;
    };
    copy(sim->outgoing_stats(), outgoing);
    copy(sim->incoming_stats(), incoming);
    return 1;
}

void net_receive(JageWorld* w) {
    if (Session* s = session(w)) {
        if (detail::active_simulated_links() == 0) {
            s->update_transport(session_now(*s));
            return;
        }
        const std::vector<Session*> list = sessions();
        flush_simulated_links(list);
        s->update_transport(session_now(*s));
        flush_simulated_links(list);
    }
}

void net_update(std::int64_t now) {
    if (now != 0) net_step_to(now);
    else release_connect_anchor();
    update_net_sessions();
}

std::int32_t net_register_prefab(JageWorld* w, std::uint64_t prefab, const char* name, std::uint32_t n, std::uint32_t mode, float importance) {
    const std::uint32_t initial = mode & 0xFFu, supported = (mode >> 8) & 7u;
    if (w == nullptr || initial > 2 || (mode & ~0x7FFu) != 0) return 0;
    GhostConfig c;
    c.name = std::string(text(name, n));
    c.mode = static_cast<NetGhostMode>(initial);
    c.supported_modes = static_cast<std::uint8_t>(supported == 0 ? 7u : supported);
    c.importance = importance > 0 ? importance : 1;
    ecs::World& world = scripting::world_of(w);
    if (ServerReplication* r = server_of(world)) return r->register_prefab(ecs::Entity::from_id(prefab), c) ? 1 : 0;
    if (ClientReplication* r = client_of(world)) return r->register_prefab(ecs::Entity::from_id(prefab), c) ? 1 : 0;
    return 0;
}

std::int32_t net_require_approval(JageWorld* w, std::int32_t on) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr) return 0;
    r->set_require_approval(on != 0);
    return 1;
}

std::uint64_t net_spawn(JageWorld* w, std::uint64_t type, std::int32_t owner) {
    if (w == nullptr) return 0;
    if (ServerReplication* r = server_of(scripting::world_of(w))) return r->spawn(type, owner).id();
    ClientReplication* c = client_of(scripting::world_of(w));
    return c != nullptr ? c->spawn_predicted(type).id() : 0;
}

void net_register_input(std::uint64_t type) { (void)register_input(type); }  // a refusal is an Error naming the type
void net_register_event(std::uint64_t type, std::uint32_t routes) { register_event_component(type, routes & (kRouteToServer | kRouteToClients)); }

std::int32_t net_send_event(JageWorld* w, std::uint64_t type, const void* value, std::uint64_t connection, std::int32_t reliable) {
    if (w == nullptr || value == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    if (ServerReplication* r = server_of(world)) return r->send_event(type, value, ecs::Entity::from_id(connection), reliable != 0) ? 1 : 0;
    if (ClientReplication* r = client_of(world)) return r->send_event(type, value, reliable != 0) ? 1 : 0;
    return 0;
}

// a system inside a step reads that step's events; code outside the steps (host frame, Presentation) every step's since its last read
std::span<const ReceivedEvent> received_of(JageWorld* w) {
    if (w == nullptr) return {};
    if (Session* s = session(w); s != nullptr && !s->stepping()) return s->received_since_read();
    ecs::World& world = scripting::world_of(w);
    if (ServerReplication* r = server_of(world)) return r->received();
    if (ClientReplication* r = client_of(world)) return r->received();
    return {};
}

std::uint32_t net_received_count(JageWorld* w) { return static_cast<std::uint32_t>(received_of(w).size()); }

std::uint64_t net_received(JageWorld* w, std::uint32_t index, void* value, std::uint32_t size, std::uint64_t* connection) {
    const std::span<const ReceivedEvent> all = received_of(w);
    if (index >= all.size()) return 0;
    return detail::copy_received(all[index], value, size, connection);
}

std::int32_t net_received_earlier(JageWorld* w, std::uint32_t index) {
    const std::span<const ReceivedEvent> all = received_of(w);
    return index < all.size() && all[index].earlier_connection ? 1 : 0;
}

InputHistory* history(JageWorld* w, std::uint64_t entity, std::uint64_t type, bool create) {
    if (w == nullptr) return nullptr;
    ecs::World& world = scripting::world_of(w);
    if (ServerReplication* r = server_of(world)) return r->input_history(ecs::Entity::from_id(entity), type, create);
    if (ClientReplication* r = client_of(world)) return r->input_history(ecs::Entity::from_id(entity), type, create);
    return nullptr;
}

void input_value(JageWorld* w, std::uint64_t type, const InputEntry& e, void* out) {
    ecs::World& world = scripting::world_of(w);
    if (const ServerReplication* r = server_of(world)) r->input_value(type, e.value, out);
    else if (const ClientReplication* c = client_of(world)) c->input_value(type, e.value, out);
}

std::uint32_t net_input_count(JageWorld* w, std::uint64_t e, std::uint64_t type) {
    const InputHistory* h = history(w, e, type, false);
    return h != nullptr ? static_cast<std::uint32_t>(h->size()) : 0;
}

std::int32_t net_input_clear_found(JageWorld* w, std::uint64_t e, std::uint64_t type) {
    InputHistory* h = history(w, e, type, false);
    if (h == nullptr) return 0;
    h->clear();
    return 1;
}

void net_input_clear(JageWorld* w, std::uint64_t e, std::uint64_t type) { (void)net_input_clear_found(w, e, type); }

std::int32_t net_input_entry(JageWorld* w, std::uint64_t e, std::uint64_t type, std::uint32_t index, std::uint32_t* tick, void* value) {
    const InputHistory* h = history(w, e, type, false);
    if (h == nullptr || index >= h->size()) return 0;
    const InputEntry& entry = (*h)[index];
    if (tick != nullptr) *tick = entry.tick.value;
    if (value != nullptr) input_value(w, type, entry, value);
    return 1;
}

std::int32_t net_input_at(JageWorld* w, std::uint64_t e, std::uint64_t type, std::uint32_t tick, std::uint32_t* found, void* value) {
    const InputHistory* h = history(w, e, type, false);
    const InputEntry* entry = h != nullptr ? h->at(NetTick{tick}) : nullptr;
    if (entry == nullptr) return 0;
    if (found != nullptr) *found = entry->tick.value;
    if (value != nullptr) input_value(w, type, *entry, value);
    return 1;
}

std::int32_t net_input_set(JageWorld* w, std::uint64_t e, std::uint64_t type, std::uint32_t tick, const void* value) {
    InputHistory* h = history(w, e, type, true);
    if (h == nullptr || value == nullptr || tick == 0) return 0;
    std::vector<std::uint8_t> image;
    ecs::World& world = scripting::world_of(w);
    if (const ServerReplication* r = server_of(world)) r->input_image(type, value, image);
    else if (const ClientReplication* c = client_of(world)) c->input_image(type, value, image);
    if (image.empty()) return 0;
    h->add(NetTick{tick}, image);
    return 1;
}

std::int32_t net_relevancy(JageWorld* w, std::uint32_t op, std::int32_t connection, std::int32_t ghost) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr) return 0;
    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(connection)) << 32) | static_cast<std::uint32_t>(ghost);
    switch (op) {
        case 0: r->relevancy_set().clear(); return 1;
        case 1: return r->relevancy_set().insert(key).second ? 1 : 0;
        case 2: return r->relevancy_set().erase(key) != 0 ? 1 : 0;
        case 3: return r->relevancy_set().contains(key) ? 1 : 0;
        default: return 0;
    }
}

std::uint32_t net_remote_address(JageWorld* w, std::uint32_t slot, char* out, std::uint32_t capacity) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr) return 0;
    const net::Address a = r->slot_address(slot);
    return a.valid() ? write_text(net::to_string(a), out, capacity) : 0;
}

std::int32_t net_raycast(JageWorld* w, std::uint32_t tick, const float* origin, const float* direction, float max_distance, std::uint64_t ignore, std::uint64_t* hit,
                         float* distance) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || origin == nullptr || direction == nullptr) return 0;
    RewindHit h;
    if (!r->lag().raycast(NetTick{tick}, schema::Vec3{origin[0], origin[1], origin[2]}, schema::Vec3{direction[0], direction[1], direction[2]}, max_distance, h,
                          ecs::Entity::from_id(ignore)))
        return 0;
    if (hit != nullptr) *hit = h.entity.id();
    if (distance != nullptr) *distance = h.distance;
    return 1;
}

std::uint32_t net_lag_rig(JageWorld* w, const float* segments, const std::uint32_t* zones, std::uint32_t count) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || segments == nullptr || count == 0 || count > 4096) return 0;
    std::vector<HitCapsule> rig(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const float* f = segments + static_cast<std::size_t>(i) * 7;
        rig[i] = HitCapsule{schema::Vec3{f[0], f[1], f[2]}, schema::Vec3{f[3], f[4], f[5]}, f[6], zones != nullptr ? zones[i] : 0};
    }
    return r->lag().add_rig(rig);
}

std::int32_t net_lag_raycast(JageWorld* w, std::uint32_t tick, float fraction, const float* origin, const float* direction, float max_distance, std::uint64_t ignore,
                             std::uint64_t* hit, float* hit_data, std::uint32_t* zone) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || origin == nullptr || direction == nullptr) return 0;
    RewindHit h;
    if (!r->lag().raycast(NetTick{tick}, fraction, schema::Vec3{origin[0], origin[1], origin[2]}, schema::Vec3{direction[0], direction[1], direction[2]}, max_distance, h,
                          ecs::Entity::from_id(ignore)))
        return 0;
    if (hit != nullptr) *hit = h.entity.id();
    if (hit_data != nullptr) {
        hit_data[0] = h.distance;
        hit_data[1] = h.point.x;
        hit_data[2] = h.point.y;
        hit_data[3] = h.point.z;
    }
    if (zone != nullptr) *zone = h.zone;
    return 1;
}

std::int32_t net_lag_raycast_world(JageWorld* w, std::uint32_t tick, float fraction, const double* origin, const double* direction, double max_distance, std::uint64_t ignore,
                                   std::uint64_t* hit, double* hit_data, std::uint32_t* zone) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || origin == nullptr || direction == nullptr) return 0;
    RewindHitWorld h;
    if (!r->lag().raycast_world(NetTick{tick}, fraction, schema::Vec3d{origin[0], origin[1], origin[2]}, schema::Vec3d{direction[0], direction[1], direction[2]}, max_distance, h,
                                ecs::Entity::from_id(ignore)))
        return 0;
    if (hit != nullptr) *hit = h.entity.id();
    if (hit_data != nullptr) {
        hit_data[0] = h.distance;
        hit_data[1] = h.point.x;
        hit_data[2] = h.point.y;
        hit_data[3] = h.point.z;
    }
    if (zone != nullptr) *zone = h.zone;
    return 1;
}

std::uint32_t net_lag_overlap_world(JageWorld* w, std::uint32_t tick, float fraction, const double* center, double radius, std::uint64_t ignore, std::uint64_t* out,
                                    std::uint32_t capacity) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || center == nullptr) return 0;
    std::vector<RewindHitWorld> hits;
    r->lag().overlap_world(NetTick{tick}, fraction, schema::Vec3d{center[0], center[1], center[2]}, schema::Vec3d{center[0], center[1], center[2]}, radius, hits,
                           ecs::Entity::from_id(ignore));
    const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(hits.size(), capacity));
    for (std::uint32_t i = 0; out != nullptr && i < n; ++i) out[i] = hits[i].entity.id();
    return static_cast<std::uint32_t>(hits.size());
}

std::int32_t net_lag_position_world(JageWorld* w, std::uint32_t tick, float fraction, std::uint64_t entity, double* out) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || out == nullptr) return 0;
    const ecs::Entity e = ecs::Entity::from_id(entity);
    schema::Vec3d pos{};
    if (fraction >= 1.0f) {
        if (!r->lag().position_world(NetTick{tick}, e, pos)) return 0;
    } else {
        const float f = std::clamp(fraction, 0.0f, 1.0f);
        schema::Vec3d b{};
        if (!r->lag().position_world(NetTick{tick}, e, b)) return 0;
        schema::Vec3d a = b;
        const NetTick prev = tick > 1 ? NetTick{tick - 1} : NetTick{tick};
        (void)r->lag().position_world(prev, e, a);
        const double df = static_cast<double>(f);
        pos = {a.x + (b.x - a.x) * df, a.y + (b.y - a.y) * df, a.z + (b.z - a.z) * df};
    }
    out[0] = pos.x;
    out[1] = pos.y;
    out[2] = pos.z;
    return 1;
}

std::int32_t net_server_set_world_space(JageWorld* w, std::uint32_t space) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || space > static_cast<std::uint32_t>(scene::WorldSpace::Geodetic)) return 0;
    r->set_world_space(static_cast<scene::WorldSpace>(space));
    return 1;
}

// The C# HitCandidate's layout, written in place into the caller's span.
struct GatherRecord {
    std::uint64_t entity;
    float position[3];
    float rotation[4];
    float scale;
    std::uint32_t rig;
    float radius;
    float center[3];
    std::uint32_t pad;
};
static_assert(sizeof(GatherRecord) == 64 && offsetof(GatherRecord, rig) == 40 && offsetof(GatherRecord, center) == 48);

std::uint32_t net_lag_gather(JageWorld* w, std::uint32_t tick, float fraction, const float* center, float reach, std::uint64_t ignore, void* candidates,
                             std::uint32_t capacity, std::uint32_t* used_tick) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr || center == nullptr) return 0;
    if (used_tick != nullptr) *used_tick = r->lag().clamp(NetTick{tick}).value;
    const std::span<const HitCandidate> found = r->lag().gather(NetTick{tick}, fraction, schema::Vec3{center[0], center[1], center[2]}, reach, ecs::Entity::from_id(ignore));
    const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(found.size(), capacity));
    auto* out = static_cast<GatherRecord*>(candidates);
    for (std::uint32_t i = 0; out != nullptr && i < n; ++i) {
        const HitCandidate& c = found[i];
        out[i] = GatherRecord{c.entity.id(), {c.position.x, c.position.y, c.position.z}, {c.rotation.x, c.rotation.y, c.rotation.z, c.rotation.w}, c.scale, c.rig, c.radius,
                              {c.center.x, c.center.y, c.center.z}, 0};
    }
    return static_cast<std::uint32_t>(found.size());
}

std::uint32_t net_view_tick(JageWorld* w, std::uint64_t shooter) {
    ServerReplication* r = w != nullptr ? server_of(scripting::world_of(w)) : nullptr;
    if (r == nullptr) return 0;
    return r->lag().view_tick(r->world(), ecs::Entity::from_id(shooter), r->tick()).value;
}

std::uint32_t net_version_status(JageWorld* w) {
    const ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    return c == nullptr ? 0 : static_cast<std::uint32_t>(c->version_status());
}

std::uint32_t net_version_refusal_text(JageWorld* w, char* out, std::uint32_t capacity) {
    const ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    return c == nullptr ? 0 : write_text(c->version_refusal_text(), out, capacity);
}

std::uint32_t net_corrections(scripting::TextOutput out, JageWorld* w) {
    const ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    if (c == nullptr) return 0;
    std::string text;
    char numbers[128];
    for (const CorrectionField& f : c->correction_fields()) {
        std::snprintf(numbers, sizeof numbers, "\t%llu\t%llu\t%.17g\t%.17g\n", static_cast<unsigned long long>(f.first), static_cast<unsigned long long>(f.near_step), f.max_difference, f.step);
        text += f.type + "\t" + f.component + "\t" + f.field + numbers;
    }
    return out.copy(text);
}

std::int32_t net_corrections_reset(JageWorld* w) {
    ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    if (c == nullptr) return 0;
    c->reset_correction_fields();
    return 1;
}

std::int32_t net_set_correction_log(JageWorld* w, std::int32_t on) {
    ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    if (c == nullptr) return 0;
    c->set_correction_log(on != 0);
    return 1;
}

std::int32_t net_draw_between_steps(JageWorld* w, std::int32_t on) {
    ClientReplication* c = w != nullptr ? client_of(scripting::world_of(w)) : nullptr;
    if (c == nullptr) return -1;
    if (on >= 0) c->set_draw_between_steps(on != 0);
    return c->config().draw_between_steps ? 1 : 0;
}

// a client world streams what the process it joined from does, also before a chunk of it is in
std::uint32_t scene_streamed_world(scripting::TextOutput out, JageWorld* w, std::uint32_t* state) {
    if (state != nullptr) std::fill_n(state, 3, 0u);
    if (w == nullptr) return 0;
    const ecs::World& world = scripting::world_of(w);
    streaming::StreamedWorld at = streaming::streamed_world_of(world);
    if (at.change == 0 && client_of(world) != nullptr) at = streaming::joined_streamed_world();
    if (state != nullptr) {
        state[0] = at.change;
        state[1] = at.ground ? 1 : 0;
        state[2] = static_cast<std::uint32_t>(at.name.size());
    }
    if (out.owned == nullptr) return static_cast<std::uint32_t>(at.name.size() + at.folder.size());
    return out.copy(at.name + at.folder);
}

std::uint32_t net_stats(scripting::TextOutput out, JageWorld* w) {
    if (w == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    core::json::Object o;
    if (const ServerReplication* r = server_of(world)) {
        const ServerStats& s = r->stats();
        o.emplace_back("role", core::json::Value("server"));
        o.emplace_back("ticks", core::json::Value(s.ticks));
        o.emplace_back("connections", core::json::Value(s.connections));
        o.emplace_back("in_game", core::json::Value(s.in_game));
        o.emplace_back("ghosts", core::json::Value(s.ghosts));
        o.emplace_back("snapshots", core::json::Value(s.snapshots));
        o.emplace_back("snapshot_bytes", core::json::Value(s.snapshot_bytes));
        o.emplace_back("inputs_applied", core::json::Value(s.inputs_applied));
        o.emplace_back("events_received", core::json::Value(s.events_received));
        o.emplace_back("events_refused", core::json::Value(s.events_refused));
        o.emplace_back("events_overflow_closed", core::json::Value(s.events_overflow_closed));
    } else if (const ClientReplication* c = client_of(world)) {
        const ClientStats& s = c->stats();
        const NetConnection* nc = world.alive(c->connection()) ? world.get_read<NetConnection>(c->connection()) : nullptr;
        const auto reason = nc != nullptr ? static_cast<net::DisconnectReason>(nc->reason) : net::DisconnectReason::None;
        o.emplace_back("role", core::json::Value("client"));
        o.emplace_back("synchronised", core::json::Value(c->synchronised()));
        o.emplace_back("disconnect_reason", core::json::Value(std::string(net::disconnect_reason_name(reason))));
        o.emplace_back("ghosts", core::json::Value(s.ghosts));
        o.emplace_back("snapshots", core::json::Value(s.snapshots));
        o.emplace_back("corrections", core::json::Value(s.corrections));
        o.emplace_back("rtt_ms", core::json::Value(s.rtt_ms));
        o.emplace_back("switches", core::json::Value(s.switches));
        o.emplace_back("switch_ms", core::json::Value(s.switch_ms));
        o.emplace_back("step_pairs", core::json::Value(s.step_pairs));
        o.emplace_back("clock_locked", core::json::Value(s.clock_locked));
        o.emplace_back("clock_unlocked_frames", core::json::Value(s.clock_unlocked_frames));
        o.emplace_back("clock_placements", core::json::Value(s.clock_placements));
        o.emplace_back("clock_placement_ticks", core::json::Value(s.clock_placement_ticks));
        o.emplace_back("clock_margin_ticks", core::json::Value(s.clock_margin_ticks));
        o.emplace_back("lead_ticks", core::json::Value(s.lead_ticks));
        o.emplace_back("command_slack", core::json::Value(s.command_slack));
        o.emplace_back("skipped_ticks", core::json::Value(s.skipped_ticks));
    } else {
        return 0;
    }
    return write_text(core::json::write(core::json::Value(std::move(o))), out);
}

struct ConnectionEventRecord {
    std::uint64_t connection;
    std::int32_t id;
    std::uint8_t state, reason;
    std::uint16_t game_code;
};
static_assert(sizeof(ConnectionEventRecord) == 16);

std::uint32_t net_connection_events(JageWorld* w, void* out, std::uint32_t capacity) {
    if (w == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    std::span<const NetConnectionEvent> events;
    if (const ServerReplication* r = server_of(world)) events = r->connection_events();
    else if (const ClientReplication* c = client_of(world)) events = c->connection_events();
    auto* records = static_cast<ConnectionEventRecord*>(out);
    for (std::size_t i = 0; records != nullptr && i < events.size() && i < capacity; ++i)
        records[i] = ConnectionEventRecord{events[i].connection.id(), events[i].id, static_cast<std::uint8_t>(events[i].state), static_cast<std::uint8_t>(events[i].reason), events[i].game_code};
    return static_cast<std::uint32_t>(events.size());
}

struct ConnectionStatsRecord {
    std::int32_t id;
    std::uint32_t newest_input, newest_snapshot, pad;
    std::uint64_t snapshots;
    double rtt_ms;
    std::uint64_t packets_sent, packets_received, packets_lost, bytes_sent, bytes_received;
    double loss;
};
static_assert(sizeof(ConnectionStatsRecord) == 80);

std::int32_t net_connection_stats(JageWorld* w, std::uint64_t connection, void* out, std::uint32_t size) {
    if (w == nullptr || out == nullptr || size < sizeof(ConnectionStatsRecord)) return 0;
    ecs::World& world = scripting::world_of(w);
    NetConnectionInfo info;
    if (const ServerReplication* r = server_of(world)) {
        if (!r->connection_info(ecs::Entity::from_id(connection), info)) return 0;
    } else if (const ClientReplication* c = client_of(world)) {
        info = c->connection_info();
    } else {
        return 0;
    }
    const net::ConnectionStats& t = info.transport;
    *static_cast<ConnectionStatsRecord*>(out) = ConnectionStatsRecord{info.id, info.newest_input.value, info.newest_snapshot.value, 0, info.snapshots, t.rtt_ms,
                                                                      t.packets_sent, t.packets_received, t.packets_lost, t.bytes_sent, t.bytes_received, t.loss};
    return 1;
}

struct GhostTypeRecord {
    std::uint64_t type, prefab, ghosts, bytes;
    std::uint32_t image_bytes, buffers;
};
static_assert(sizeof(GhostTypeRecord) == 40);

std::vector<GhostTypeStats> ghost_types_of(JageWorld* w) {
    if (w == nullptr) return {};
    ecs::World& world = scripting::world_of(w);
    if (const ServerReplication* r = server_of(world)) return r->type_stats();
    if (const ClientReplication* c = client_of(world)) return c->type_stats();
    return {};
}

std::uint32_t net_ghost_types(JageWorld* w, void* out, std::uint32_t capacity) {
    const std::vector<GhostTypeStats> types = ghost_types_of(w);
    auto* records = static_cast<GhostTypeRecord*>(out);
    for (std::size_t i = 0; records != nullptr && i < types.size() && i < capacity; ++i)
        records[i] = GhostTypeRecord{types[i].type, types[i].prefab.id(), types[i].ghosts, types[i].bytes, types[i].image_bytes, types[i].buffers};
    return static_cast<std::uint32_t>(types.size());
}

std::uint32_t net_ghost_type_name(JageWorld* w, std::uint32_t index, char* out, std::uint32_t capacity) {
    const std::vector<GhostTypeStats> types = ghost_types_of(w);
    return index < types.size() ? write_text(types[index].name, out, capacity) : 0;
}

std::uint32_t net_statistics(JageWorld* w, std::uint64_t* out, std::uint32_t count) {
    if (w == nullptr || out == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    std::uint64_t v[13] = {};
    if (const ServerReplication* r = server_of(world)) {
        const ServerStats& s = r->stats();
        const std::uint64_t values[13] = {s.snapshots, s.snapshot_bytes, s.ghosts, s.connections, s.in_game, s.commands, s.events_sent, s.events_received, s.inputs_invalid,
                                          s.inputs_refused, 0, r->tick().value, s.events_overflow_closed};
        std::copy(std::begin(values), std::end(values), v);
    } else if (const ClientReplication* c = client_of(world)) {
        const ClientStats& s = c->stats();
        const NetConnectionInfo info = c->connection_info();
        const std::uint64_t values[13] = {s.snapshots, s.snapshot_bytes, s.ghosts, info.id != 0 ? 1u : 0u, world.has<NetInGame>(c->connection()) ? 1u : 0u, s.commands,
                                          s.events_sent, s.events_received, 0, 0, s.corrections, info.newest_snapshot.value, 0};
        std::copy(std::begin(values), std::end(values), v);
    } else {
        return 0;
    }
    const std::uint32_t n = std::min<std::uint32_t>(count, 13);
    std::copy(v, v + n, out);
    return n;
}


std::int32_t net_simulated_pose(JageWorld* w, std::uint64_t e, float* out) {
    Session* s = session(w);
    scene::Transform t;
    if (s == nullptr || s->client() == nullptr || out == nullptr || !s->client()->simulated_pose(ecs::Entity::from_id(e), t)) return 0;
    const float v[7] = {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w};
    std::copy(v, v + 7, out);
    return 1;
}

std::int32_t net_correction_offset(JageWorld* w, std::uint64_t e, float* out) {
    Session* s = session(w);
    schema::Vec3 p{};
    schema::Quat r{};
    if (s == nullptr || s->client() == nullptr || out == nullptr || !s->client()->correction_offset(ecs::Entity::from_id(e), p, r)) return 0;
    const float v[7] = {p.x, p.y, p.z, r.x, r.y, r.z, r.w};
    std::copy(v, v + 7, out);
    return 1;
}

std::int32_t net_close(JageWorld* w, std::uint32_t reason) {
    Session* s = session(w);
    if (s == nullptr || s->client() == nullptr) return 0;
    s->disconnect(reason > static_cast<std::uint32_t>(NetDisconnectReason::ClosedByPeer) ? NetDisconnectReason::Requested : static_cast<NetDisconnectReason>(reason));
    return 1;
}

void fill(JageApi& t) {
    t.net_voice_route = [](JageWorld* w, std::int32_t speaker, std::int32_t listener, std::int32_t enabled) -> std::int32_t {
        Session* s = session(w);
        return s && s->server() && s->server()->set_voice_route(speaker, listener, enabled != 0);
    };
    t.net_voice_relay = [](JageWorld* w, std::int32_t enabled) -> std::int32_t {
        Session* s = session(w);
        if (!s || !s->server()) return 0;
        s->server()->set_voice_relay(enabled != 0);
        return 1;
    };
    t.net_world_create = &net_world_create;
    t.net_world_destroy = &net_world_destroy;
    t.net_world_role = &net_world_role;
    t.net_listen = &net_listen;
    t.net_relay_listen = &net_relay_listen;
    t.net_relay_grant = &net_relay_grant;
    t.net_relay_connect = &net_relay_connect;
    t.net_relay_feed = &net_relay_feed;
    t.net_relay_take = &net_relay_take;
    t.net_relay_quality = &net_relay_quality;
    t.net_relay_revoke = &net_relay_revoke;
    t.net_relay_udp = &net_relay_udp;
    t.net_relay_route = &net_relay_route;
    t.net_relay_exchange = &net_relay_exchange;
    t.net_connect = &net_connect;
    t.net_connect_token = &net_connect_token;
    t.net_connect_endpoint = &net_connect_endpoint;
    t.net_issue_token = &net_issue_token;
    t.net_disconnect = &net_disconnect;
    t.net_update = &net_update;
    t.net_receive = &net_receive;
    t.net_register_prefab = &net_register_prefab;
    t.net_spawn = &net_spawn;
    t.net_register_input = &net_register_input;
    t.net_register_event = &net_register_event;
    t.net_send_event = &net_send_event;
    t.net_received_count = &net_received_count;
    t.net_received = &net_received;
    t.net_received_earlier = &net_received_earlier;
    t.net_input_count = &net_input_count;
    t.net_input_clear = &net_input_clear;
    t.net_input_entry = &net_input_entry;
    t.net_input_at = &net_input_at;
    t.net_input_set = &net_input_set;
    t.net_relevancy = &net_relevancy;
    t.net_remote_address = &net_remote_address;
    t.net_raycast = &net_raycast;
    t.net_view_tick = &net_view_tick;
    t.net_stats = &scripting::TextCalls<&net_stats>::copy;
    t.net_stats_snapshot = &scripting::TextCalls<&net_stats>::snapshot;
    t.net_require_approval = &net_require_approval;
    t.net_lag_rig = &net_lag_rig;
    t.net_lag_raycast = &net_lag_raycast;
    t.net_lag_gather = &net_lag_gather;
    t.net_switch_server = &net_switch_server;
    t.net_switch_server_from = &net_switch_server_from;
    t.net_connection_events = &net_connection_events;
    t.net_connection_stats = &net_connection_stats;
    t.net_ghost_types = &net_ghost_types;
    t.net_ghost_type_name = &net_ghost_type_name;
    t.net_statistics = &net_statistics;
    t.net_input_clear_found = &net_input_clear_found;
    t.net_simulated_pose = &net_simulated_pose;
    t.net_correction_offset = &net_correction_offset;
    t.net_close = &net_close;
    t.net_version_status = &net_version_status;
    t.net_version_refusal_text = &net_version_refusal_text;
    t.net_corrections_snapshot = &scripting::TextCalls<&net_corrections>::snapshot;
    t.net_corrections_reset = &net_corrections_reset;
    t.net_set_correction_log = &net_set_correction_log;
    t.net_draw_between_steps = &net_draw_between_steps;
    t.scene_streamed_world = &scripting::TextCalls<&scene_streamed_world>::snapshot;
    t.net_connect_simulated = &net_connect_simulated;
    t.net_connect_token_simulated = &net_connect_token_simulated;
    t.net_simulated_link_profile = &net_simulated_link_profile;
    t.net_simulated_link_stats = &net_simulated_link_stats;
    t.net_lag_raycast_world = &net_lag_raycast_world;
    t.net_lag_overlap_world = &net_lag_overlap_world;
    t.net_lag_position_world = &net_lag_position_world;
    t.net_server_set_world_space = &net_server_set_world_space;
}

// a player's frame is a real-time update: like net_update(0) it ends an unstepped connect's anchor
void frame_end() {
    if (sessions().empty()) return;
    release_connect_anchor();
    update_net_sessions();
}

const schema::Registration g_abi{[] {
    scripting::provide(&fill);
    scripting::on_frame_end(&frame_end);
}};

}  // namespace

std::int64_t network_clock_ns() { return net_now(); }
namespace detail {
std::uint64_t copy_received(const ReceivedEvent& e, void* value, std::uint32_t size, std::uint64_t* connection) {
    if (value != nullptr && size != 0 && !e.value.empty()) std::memcpy(value, e.value.data(), std::min<std::size_t>(size, e.value.size()));
    if (connection != nullptr) *connection = e.connection.id();
    return e.type;
}

NetworkClockState network_clock_state_for_tests() {
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    return c.s;
}
void set_network_clock_state_for_tests(const NetworkClockState& state) {
    NetClock& c = net_clock();
    std::lock_guard lock(c.mutex);
    c.s = state;
}
}  // namespace detail
}  // namespace jage::replication
