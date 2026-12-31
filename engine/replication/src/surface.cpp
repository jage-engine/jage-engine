// The protocol version of a build, the version message, disconnect reasons in replication's terms, a ghost type's statistics.
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/version.hpp"
#include "jage/net/token.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/host.hpp"

namespace jage::replication {
namespace {

constexpr std::uint64_t kFnvPrime = 1099511628211ull;
constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;

void mix(std::uint64_t& h, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        h ^= (v >> (i * 8)) & 0xffu;
        h *= kFnvPrime;
    }
}

void mix_type(std::uint64_t& h, const schema::Type& t) {
    mix(h, t.hash);
    for (const schema::Field& f : t.fields) {
        mix(h, core::fnv1a64(f.name));
        mix(h, static_cast<std::uint64_t>(f.kind) | static_cast<std::uint64_t>(f.element) << 8 | static_cast<std::uint64_t>(f.send_to) << 16);
        mix(h, static_cast<std::uint64_t>(f.offset) | static_cast<std::uint64_t>(f.size) << 32);
        mix(h, static_cast<std::uint64_t>(f.count) | static_cast<std::uint64_t>(f.element_size) << 32);
        mix(h, f.type);
        mix(h, static_cast<std::uint64_t>(f.replicated) | static_cast<std::uint64_t>(f.interpolated) << 1 | static_cast<std::uint64_t>(f.not_sent) << 2);
        mix(h, f.quant.bits);
        mix(h, std::bit_cast<std::uint64_t>(f.quant.min));
        mix(h, std::bit_cast<std::uint64_t>(f.quant.max));
        mix(h, std::bit_cast<std::uint64_t>(f.quant.precision));
    }
}

bool has_replicated_field(const schema::Type& t) noexcept {
    for (const schema::Field& f : t.fields)
        if (f.replicated) return true;
    return false;
}

bool travels(const schema::Type& t, std::uint32_t routes, bool input) noexcept { return (t.is_event && t.route != schema::EventRoute::Local) || routes != 0 || input; }

}  // namespace

std::string unstated_network_type(const schema::Type& t, std::span<const core::ModuleIdentity> modules) {
    const auto m = std::ranges::find(modules, t.module, &core::ModuleIdentity::name);
    if (t.module.empty() || m == modules.end()) return {};
    const std::string what = "the module " + std::string(m->name) + " declares " + std::string(t.name) + ", which travels over the network, ";
    constexpr const char* kLists[] = {"LIBRARIES", "CLIENT_LIBRARIES", "SERVER_LIBRARIES", "EDITOR_LIBRARIES"};
    if (t.place != schema::LibraryPlace::Everywhere)
        return what + "in a library of " + kLists[static_cast<std::size_t>(t.place)] + ": server and client could never agree on it, so it belongs in LIBRARIES";
    if (!m->network_types) return what + "and its jage_module() does not say NETWORK_TYPES: a client without the module could not join";
    return {};
}

std::string unstated_network_type(std::span<const core::ModuleIdentity> modules) {
    if (modules.empty()) return {};
    for (const schema::Type* t : schema::types()) {
        if (t == nullptr || t->module.empty()) continue;
        if (!travels(*t, event_component_routes(t->hash), t->is_component && is_input(t->hash)) && !(t->is_component && has_replicated_field(*t))) continue;
        if (std::string why = unstated_network_type(*t, modules); !why.empty()) return why;
    }
    return {};
}

NetProtocolVersion protocol_version(std::uint32_t game) {
    NetProtocolVersion v;
    v.engine = static_cast<std::uint32_t>(net::kDefaultProtocolId & 0xffffffffu);
    v.game = game;
    std::uint64_t events = kFnvOffset, components = kFnvOffset;
    for (const schema::Type* t : schema::types()) {
        if (t == nullptr || t->client) continue;
        const std::uint32_t routes = event_component_routes(t->hash);
        const bool input = t->is_component && is_input(t->hash);
        if (travels(*t, routes, input)) {
            mix_type(events, *t);
            mix(events, static_cast<std::uint64_t>(t->route) | static_cast<std::uint64_t>(routes) << 8 | static_cast<std::uint64_t>(input) << 16);
        }
        if (t->is_component && has_replicated_field(*t)) mix_type(components, *t);
    }
    v.events = events;
    v.components = components;
    v.code = scripting::running_code_value();
    v.build = build_part();
    return v;
}

std::string code_text(std::uint64_t code) {
    char t[17];
    std::snprintf(t, sizeof t, "%016llx", static_cast<unsigned long long>(code));
    return t;
}
std::string build_text(std::uint64_t build) {
    // a commit is 48 bits; a peer that sets more is shown whole, so two values that differ never print the same
    char t[17];
    std::snprintf(t, sizeof t, build > 0xffffffffffffull ? "%016llx" : "%012llx", static_cast<unsigned long long>(build));
    return t;
}
namespace {

struct PartWords {
    std::uint32_t bit;
    std::string_view runs;    // the server's line: "connection 7 runs <runs>"
    std::string_view name;    // the equal list
};
constexpr PartWords kParts[] = {
    {kVersionEngine, "another engine wire format", "engine"}, {kVersionGame, "another game version", "game"},
    {kVersionEvents, "other network events", "events"},       {kVersionComponents, "other replicated components", "components"},
    {kVersionCode, "other game code", "code"},                {kVersionBuild, "another engine build", "build"},
};

// "<name> <theirs> against this server's <ours>"
std::string part_values(std::uint32_t bit, const NetProtocolVersion& c, const NetProtocolVersion& s) {
    switch (bit) {
    case kVersionEngine: return "engine " + std::to_string(c.engine) + " against this server's " + std::to_string(s.engine);
    case kVersionGame: return "game " + std::to_string(c.game) + " against this server's " + std::to_string(s.game);
    case kVersionEvents: return "events " + code_text(c.events) + " against this server's " + code_text(s.events);
    case kVersionComponents: return "components " + code_text(c.components) + " against this server's " + code_text(s.components);
    case kVersionCode: return "code " + code_text(c.code) + " against this server's " + code_text(s.code);
    default: return "build " + build_text(c.build) + " against this server's " + build_text(s.build);
    }
}

// "a, b and c"
std::string listed(const std::vector<std::string_view>& words, std::string_view last_join) {
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i != 0) out += i + 1 == words.size() ? last_join : std::string_view(", ");
        out += words[i];
    }
    return out;
}

// the parts the client sees differ: code and build only where the server's is known; a reply it read has this engine's part
std::uint32_t seen_parts(const NetProtocolVersion& c, const NetProtocolVersion& s) noexcept { return refused_parts(c, s, {}) & ~kVersionEngine; }

}  // namespace

std::uint32_t refused_parts(const NetProtocolVersion& c, const NetProtocolVersion& s, std::span<const AcceptedVersion> accept) noexcept {
    const auto accepted = [&](VersionPart part, std::uint64_t value) {
        for (const AcceptedVersion& a : accept)
            if (a.part == part && a.value == value) return true;
        return false;
    };
    std::uint32_t m = 0;
    if (c.engine != s.engine) m |= kVersionEngine;
    if (c.game != s.game) m |= kVersionGame;
    if (c.events != s.events) m |= kVersionEvents;
    if (c.components != s.components) m |= kVersionComponents;
    if (s.code != 0 && c.code != s.code && !accepted(VersionPart::Code, c.code)) m |= kVersionCode;
    if (s.build != 0 && c.build != s.build && !accepted(VersionPart::Build, c.build)) m |= kVersionBuild;
    return m;
}

NetVersionStatus detail::protocol_status(std::uint64_t local, std::uint64_t target) noexcept {
    if (local == target) return NetVersionStatus::None;
    constexpr auto family = net::kDefaultProtocolId >> 16;
    if (local >> 16 != family || target >> 16 != family) return NetVersionStatus::Incompatible;
    return local < target ? NetVersionStatus::UpdateRequired : NetVersionStatus::ServerOutdated;
}

NetVersionStatus detail::refusal_status(const NetProtocolVersion& client, const NetProtocolVersion* server) noexcept {
    if (server == nullptr) return NetVersionStatus::Incompatible;
    if (client.engine != server->engine) {
        constexpr auto prefix = net::kDefaultProtocolId & 0xffffffff00000000ull;
        return protocol_status(prefix | client.engine, prefix | server->engine);
    }
    if (client.game != server->game) return client.game < server->game ? NetVersionStatus::UpdateRequired : NetVersionStatus::ServerOutdated;
    return NetVersionStatus::Incompatible;
}

std::string detail::version_advice(NetVersionStatus status) {
    switch (status) {
    case NetVersionStatus::UpdateRequired: return "Update required. Update your game before joining this server.";
    case NetVersionStatus::ServerOutdated: return "Server outdated. Ask the server operator to update or choose another server.";
    case NetVersionStatus::Incompatible: return "Incompatible version. Check that you and the server are using the same game build.";
    case NetVersionStatus::None: return {};
    }
    return {};
}

std::string version_refusal_text(const NetProtocolVersion& c, const NetProtocolVersion* s) {
    std::string text = detail::version_advice(detail::refusal_status(c, s));
    if (s == nullptr) return text;
    if (c.engine != s->engine)
        return text + " Network protocol (yours " + std::to_string(c.engine) + ", the server's " + std::to_string(s->engine) + ").";
    const std::uint32_t m = seen_parts(c, *s);
    const auto sentence = [&](std::string_view what, const std::string& yours, const std::string& theirs) {
        if (!text.empty()) text += ' ';
        text += "The server runs " + std::string(what) + " (yours " + yours + ", the server's " + theirs + ").";
    };
    if (m & kVersionCode) sentence("another version of the game", c.code == 0 ? std::string("has no sources hash") : code_text(c.code), code_text(s->code));
    if (m & kVersionBuild) sentence("another engine build", c.build == 0 ? std::string("is unknown") : build_text(c.build), build_text(s->build));
    if (m & kVersionGame) sentence("another game version", std::to_string(c.game), std::to_string(s->game));
    if (m & kVersionEvents) sentence("other network events", code_text(c.events), code_text(s->events));
    if (m & kVersionComponents) sentence("other replicated components", code_text(c.components), code_text(s->components));
    return text;
}

std::uint64_t build_part() noexcept {
    const std::string_view commit = core::build_commit();
    if (commit.size() < 12) return 0;
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 12; ++i) {
        const char ch = commit[i];
        const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | static_cast<std::uint64_t>(d);
    }
    return v;
}

namespace {
std::mutex& accept_mutex() {
    static std::mutex* m = new std::mutex();
    return *m;
}
std::vector<AcceptedVersion>& accept_list() {
    static auto* list = new std::vector<AcceptedVersion>();
    return *list;
}
}  // namespace

void set_serve_accept(std::span<const AcceptedVersion> accept) {
    const std::lock_guard lock(accept_mutex());
    accept_list().assign(accept.begin(), accept.end());
}

std::vector<AcceptedVersion> serve_accept() {
    const std::lock_guard lock(accept_mutex());
    return accept_list();
}

namespace detail {

GhostTypeStats type_stats_of(const GhostType& t) {
    GhostTypeStats s{t.name, t.hash, t.ghosts, t.bytes, t.kbps};
    s.prefab = t.prefab;
    for (const std::uint64_t c : t.components) {
        const Program* p = replicated_program(c);
        if (p == nullptr || p->type == nullptr) continue;
        s.image_bytes += p->type->size;
        s.buffers += p->buffers;
    }
    return s;
}

void write_version(BitWriter& w, const NetProtocolVersion& v) {
    w.write(static_cast<std::uint8_t>(Msg::Version), 8);
    w.write(v.engine, 32);
    w.write(v.game, 32);
    w.write(v.events, 64);
    w.write(v.components, 64);
    w.write(v.code, 64);
    w.write(v.build, 64);
}

VersionRead read_version(BitReader& r, NetProtocolVersion& v) {
    v = NetProtocolVersion{};
    v.engine = static_cast<std::uint32_t>(r.read(32));
    if (!r.ok()) return VersionRead::Malformed;
    // another engine's message is read no further: its length is its own
    if (v.engine != static_cast<std::uint32_t>(net::kDefaultProtocolId & 0xffffffffu)) return VersionRead::OtherEngine;
    v.game = static_cast<std::uint32_t>(r.read(32));
    v.events = r.read(64);
    v.components = r.read(64);
    v.code = r.read(64);
    v.build = r.read(64);
    return r.ok() && r.remaining() < 8 ? VersionRead::Ok : VersionRead::Malformed;
}

std::string debug_release_note(const scripting::RunningCode& own, std::uint64_t own_code, std::uint64_t other_code, std::string_view own_side, std::string_view other_side) {
    if (own_code == 0 || other_code == 0 || own_code == other_code || own.value != own_code) return {};
    const bool known = std::find(own.other.begin(), own.other.end(), other_code) != own.other.end();
    if (!known && !own.debug) return {};
    const std::string where = " (--code, in the editor Play > Debug Code)", other(other_side);
    // two Debug builds of changed sources differ as well
    if (!known) return std::string(own_side) + " runs Debug code: when " + other + " runs Release code, start both the same way" + where + ", else both from the same scripts";
    return std::string(own_side) + " runs " + (own.debug ? "Debug" : "Release") + " code and " + other + " the " + (own.debug ? "Release" : "Debug") + " code of the same game: start both as Debug or both as Release" + where;
}

std::string client_refusal_text(const NetProtocolVersion& c, const NetProtocolVersion* s, const scripting::RunningCode& own) {
    const std::string text = version_refusal_text(c, s);
    const std::string note = s == nullptr || c.engine != s->engine ? std::string() : debug_release_note(own, c.code, s->code, "This game", "the server");
    return note.empty() ? text : text + " " + note + ".";
}

std::string refusal_line(std::int32_t id, std::uint32_t mask, const NetProtocolVersion& c, const NetProtocolVersion& s, bool other_engine, const scripting::RunningCode& own) {
    std::vector<std::string_view> runs, equal;
    std::string values;
    for (const PartWords& p : kParts) {
        if (mask & p.bit) {
            runs.push_back(p.runs);
            if (!values.empty()) values += ", ";
            values += part_values(p.bit, c, s);
        } else {
            equal.push_back(p.name);
        }
    }
    std::string line = "connection " + std::to_string(id) + " runs " + listed(runs, " and ") + " (" + values;
    if (other_engine) line += "; the other parts unread";
    else if (!equal.empty()) line += "; " + listed(equal, " and ") + " equal";
    line += "): disconnected (VersionMismatch)";
    const std::string note = other_engine || (mask & kVersionCode) == 0 ? std::string() : debug_release_note(own, s.code, c.code, "this server", "the client");
    return note.empty() ? line : line + "; " + note;
}

std::string client_refusal_line(const NetProtocolVersion& c, const NetProtocolVersion* s, const scripting::RunningCode& own) {
    std::string line = "the server closed the connection: version-mismatch";
    if (s == nullptr) return line + " (its version did not arrive, so the parts that differ are not known)";
    if (c.engine != s->engine) return line + ", it runs another engine wire format (" + part_values(kVersionEngine, c, *s) + ")";
    const std::uint32_t m = seen_parts(c, *s);
    for (const PartWords& p : kParts) {
        if ((m & p.bit) == 0) continue;
        line += ", it runs " + std::string(p.runs) + " (this client's ";
        switch (p.bit) {
        case kVersionGame: line += std::to_string(c.game) + ", the server's " + std::to_string(s->game); break;
        case kVersionEvents: line += code_text(c.events) + ", the server's " + code_text(s->events); break;
        case kVersionComponents: line += code_text(c.components) + ", the server's " + code_text(s->components); break;
        case kVersionCode: line += code_text(c.code) + ", the server's " + code_text(s->code); break;
        default: line += build_text(c.build) + ", the server's " + build_text(s->build); break;
        }
        line += ")";
    }
    if ((m & kVersionCode) && c.code == 0) {
        const std::string_view kind = own.kind == scripting::CodeKind::Untrusted ? "untrusted" : own.kind == scripting::CodeKind::Unknown ? "unknown" : "none (no C# game)";
        line += "; this client's game code is " + std::string(kind);
    }
    if ((m & kVersionBuild) && c.build == 0) line += "; this client's engine build is unknown";
    const std::string note = debug_release_note(own, c.code, s->code, "this client", "the server");
    return note.empty() ? line : line + "; " + note;
}

NetDisconnectReason reason_of(net::DisconnectReason r, bool closed_here) noexcept {
    if (r == net::DisconnectReason::Requested && !closed_here) return NetDisconnectReason::ClosedByPeer;
    return static_cast<NetDisconnectReason>(r);
}

net::DisconnectReason wire_reason(NetDisconnectReason r) noexcept {
    if (r == NetDisconnectReason::None || r > static_cast<NetDisconnectReason>(net::kLastWireReason)) return net::DisconnectReason::Requested;
    return static_cast<net::DisconnectReason>(r);
}

std::string lost_connection_line(std::int32_t connection, net::DisconnectReason reason, std::uint16_t game_code, bool by_server) {
    std::string line = "connection " + std::to_string(connection) + (by_server ? " was closed by the server (" : " is lost (") + std::string(net::disconnect_reason_name(reason)) + ")";
    if (game_code != 0) line += ", game code " + std::to_string(game_code);
    if (reason == net::DisconnectReason::Timeout) line += by_server ? ": it heard nothing from this client for longer than a connection outlives" : ": nothing came from the server for longer than a connection outlives";
    return line;
}

std::string server_stands_line(std::int32_t connection) {
    return "connection " + std::to_string(connection) + " waits for the server: its process lives and takes no step (its player's machine loads, or the system stopped the app)";
}
std::string server_runs_line(std::int32_t connection, float seconds) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", static_cast<double>(seconds));
    return "connection " + std::to_string(connection) + " goes on: the server takes steps again after " + text + " s";
}

static_assert(static_cast<int>(NetDisconnectReason::Requested) == static_cast<int>(net::DisconnectReason::Requested));
static_assert(static_cast<int>(NetDisconnectReason::ServerShutdown) == static_cast<int>(net::DisconnectReason::ServerShutdown));
static_assert(static_cast<int>(NetDisconnectReason::AuthenticationFailed) == static_cast<int>(net::DisconnectReason::AuthenticationFailed));
static_assert(static_cast<int>(NetDisconnectReason::ClosedByPeer) == static_cast<int>(net::DisconnectReason::ClosedByPeer));

}  // namespace detail
}  // namespace jage::replication
