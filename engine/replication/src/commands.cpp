// `jage net session host|join|play|bench` (the MCP twin is cli.net) and the test-scene probe of replication.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/command.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/host.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/bench.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/view.hpp"

namespace jage::replication {
namespace {

// The usage of `jage net`, which holds the `session <subcommand>` segments: the one description of the options.
int usage_error() {
    std::fputs(core::usage_text(*core::find_command("net")).c_str(), stdout);
    return 2;
}

struct Args {
    std::span<const std::string_view> a;
    [[nodiscard]] std::string_view value(std::string_view name, std::string_view fallback = {}) const {
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == name) return a[i + 1];
        return fallback;
    }
    [[nodiscard]] std::vector<std::string_view> values(std::string_view name) const {
        std::vector<std::string_view> out;
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == name) out.push_back(a[i + 1]);
        return out;
    }
    [[nodiscard]] bool flag(std::string_view name) const { return std::find(a.begin(), a.end(), name) != a.end(); }
    [[nodiscard]] std::string_view positional() const {
        for (std::size_t i = 1; i < a.size(); ++i) {
            if (a[i].starts_with("--")) {
                if (i + 1 < a.size() && !a[i + 1].starts_with("--") && a[i] != "--json" && a[i] != "--thin" && a[i] != "--until-synchronised" && a[i] != "--lan" && a[i] != "--corrections" &&
                    a[i] != "--correction-log" && a[i] != "--world-hash" && a[i] != "--view" && a[i] != "--no-overlay")
                    ++i;
                continue;
            }
            return a[i];
        }
        return {};
    }
    template <class T>
    [[nodiscard]] bool number(std::string_view name, T& out) const {
        const std::string_view v = value(name);
        if (v.empty()) return true;
        if constexpr (std::is_floating_point_v<T>) {
            const std::string text(v);
            char* end = nullptr;
            out = static_cast<T>(std::strtod(text.c_str(), &end));
            return end == text.c_str() + text.size();
        } else {
            const auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), out);
            return ec == std::errc() && p == v.data() + v.size();
        }
    }
};

// The first option a subcommand does not know, or a second positional argument; empty when all are known.
std::string unknown_option(std::string_view sub, std::span<const std::string_view> args) {
    const std::string usage(core::find_command("net")->usage);
    std::size_t positional = 0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view o = args[i];
        if (!o.starts_with("--")) {
            if (sub == "join" && positional++ == 0) continue;
            return std::string(o);
        }
        // known when the subcommand's usage line names it
        const std::size_t line = usage.find("session " + std::string(sub) + " ");
        const std::size_t end = usage.find(" | session ", line + 1);
        const std::string_view text = std::string_view(usage).substr(line, end == std::string::npos ? std::string::npos : end - line);
        const std::string token = "[" + std::string(o) + " ";
        const std::string token_end = "[" + std::string(o) + "]";
        const std::string token_mid = std::string(o) + " <";
        const bool named = text.find(token) != std::string_view::npos || text.find(token_end) != std::string_view::npos || text.find(token_mid) != std::string_view::npos ||
                           text.find("(" + std::string(o)) != std::string_view::npos || text.find("| " + std::string(o)) != std::string_view::npos;
        if (!named) return std::string(o);
        const bool flag = o == "--json" || o == "--thin" || o == "--until-synchronised" || o == "--interest-hash" || o == "--wire-hash" || o == "--predict" || o == "--corrections" || o == "--correction-log" || o == "--world-hash" || o == "--view" || o == "--no-overlay" || (o == "--lan" && (sub == "join" || i + 1 >= args.size() || args[i + 1].starts_with("--")));
        if (!flag) ++i;  // the option's value
    }
    return {};
}

int fail(std::string_view message) {
    core::emit(core::Severity::Error, "net", message);
    return 2;
}

bool parse_key(std::string_view hex, net::Key& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto [p, ec] = std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, out[i], 16);
        if (ec != std::errc() || p != hex.data() + 2 * i + 2) return false;
    }
    return true;
}

bool parse_origin(std::string_view text, double out[3]) {
    const std::size_t c1 = text.find(',');
    if (c1 == std::string_view::npos) return false;
    const std::size_t c2 = text.find(',', c1 + 1);
    if (c2 == std::string_view::npos || text.find(',', c2 + 1) != std::string_view::npos) return false;
    const std::string_view parts[3] = {text.substr(0, c1), text.substr(c1 + 1, c2 - c1 - 1), text.substr(c2 + 1)};
    for (int i = 0; i < 3; ++i) {
        if (parts[i].empty()) return false;
        const std::string s(parts[i]);
        char* end = nullptr;
        out[i] = std::strtod(s.c_str(), &end);
        if (end != s.c_str() + s.size() || !std::isfinite(out[i])) return false;
    }
    return true;
}

// --key's token key: 64 hex digits from env:<VARIABLE> or file:<path>, never the key itself
bool token_key(std::string_view source, std::string_view command, net::Key& key, std::string& error) {
    const std::string option = std::string(command) + ": --key";
    std::string hex;
    const platform::WipeOnExit wipe_hex(hex);
    if (!platform::read_secret(option, source, hex, error)) return false;
    if (!parse_key(hex, key)) { error = option + " names 64 hex digits"; return false; }
    return true;
}

// With `corrections`, the client's correction table: a "corrected_fields" array in JSON, else the table after the line.
void print_client(const char* who, const ClientReplication& c, bool json, bool last, bool corrections = false) {
    const ClientStats& s = c.stats();
    const bool synced = c.synchronised();
    if (json) {
        std::printf("{\"who\":\"%s\",\"synchronised\":%s,\"ghosts\":%llu,\"snapshots\":%llu,\"snapshot_bytes\":%llu,\"stale\":%llu,\"malformed\":%llu,\"corrections\":%llu,"
                    "\"resimulated_ticks\":%llu,\"rtt_ms\":%.2f,\"interpolation_ticks\":%.2f,\"jitter_ticks\":%.2f,\"command_slack\":%.2f,\"lead_ticks\":%.2f,"
                    "\"extrapolated\":%llu,\"extrapolated_ticks_max\":%.2f,\"resync_max\":%.3f,\"resync_snaps\":%llu,\"skipped_ticks\":%llu,\"reconcile_skipped\":%llu,\"ticks_unsent\":%llu,"
                    "\"clock_error_ticks\":%.3f,\"clock_placements\":%llu,\"clock_margin_ticks\":%.3f,\"step_pairs\":%llu,\"clock_locked\":%s,\"clock_unlocked_frames\":%llu,\"clock_placement_ticks\":%.3f,\"timelines\":%llu,\"snapshots_of_old_timeline\":%llu",
                    who, synced ? "true" : "false", static_cast<unsigned long long>(s.ghosts), static_cast<unsigned long long>(s.snapshots),
                    static_cast<unsigned long long>(s.snapshot_bytes), static_cast<unsigned long long>(s.stale), static_cast<unsigned long long>(s.malformed),
                    static_cast<unsigned long long>(s.corrections), static_cast<unsigned long long>(s.resimulated_ticks), s.rtt_ms, s.interpolation_ticks, s.jitter_ticks, s.command_slack,
                    s.lead_ticks, static_cast<unsigned long long>(s.extrapolated), s.extrapolated_ticks_max, s.resync_max, static_cast<unsigned long long>(s.resync_snaps),
                    static_cast<unsigned long long>(s.skipped_ticks), static_cast<unsigned long long>(s.reconcile_skipped), static_cast<unsigned long long>(s.ticks_unsent), s.clock_error_ticks,
                    static_cast<unsigned long long>(s.clock_placements), s.clock_margin_ticks, static_cast<unsigned long long>(s.step_pairs), s.clock_locked ? "true" : "false",
                    static_cast<unsigned long long>(s.clock_unlocked_frames), s.clock_placement_ticks, static_cast<unsigned long long>(s.timelines),
                    static_cast<unsigned long long>(s.snapshots_of_old_timeline));
        if (corrections) {
            std::printf(",\"corrected_fields\":[");
            const std::vector<CorrectionField> rows = c.correction_fields();
            for (std::size_t i = 0; i < rows.size(); ++i)
                std::printf("%s{\"type\":\"%s\",\"component\":\"%s\",\"field\":\"%s\",\"first\":%llu,\"near_step\":%llu,\"max_difference\":%.9g,\"step\":%.9g}", i == 0 ? "" : ",",
                            rows[i].type.c_str(), rows[i].component.c_str(), rows[i].field.c_str(), static_cast<unsigned long long>(rows[i].first),
                            static_cast<unsigned long long>(rows[i].near_step), rows[i].max_difference, rows[i].step);
            std::printf("]");
        }
        std::printf("}%s", last ? "" : ",");
    } else {
        std::printf("%s: %s, %llu ghosts, %llu snapshots (%llu bytes, %llu stale), %llu corrections, %llu ticks resimulated, rtt %.1f ms, interpolation %.2f ticks (jitter %.2f), "
                    "input slack %.2f ticks, lead %.2f ticks, %llu steps run on (at most %.2f ticks), re-sync at most %.3f m (%llu shown at once), "
                "%llu ticks skipped, %llu server states left unchecked, %llu ticks unsent, clock %.3f ticks off its bound (%llu placements, %.3f ticks off a boundary), %llu step pairs, %s to its frames (%llu frames unlocked, placed %.3f ticks), %llu server timelines followed (%llu older snapshots dropped)\n",
                    who, synced ? "synchronised" : "not synchronised", static_cast<unsigned long long>(s.ghosts), static_cast<unsigned long long>(s.snapshots),
                    static_cast<unsigned long long>(s.snapshot_bytes), static_cast<unsigned long long>(s.stale), static_cast<unsigned long long>(s.corrections),
                    static_cast<unsigned long long>(s.resimulated_ticks), s.rtt_ms, s.interpolation_ticks, s.jitter_ticks, s.command_slack, s.lead_ticks,
                    static_cast<unsigned long long>(s.extrapolated), s.extrapolated_ticks_max, s.resync_max, static_cast<unsigned long long>(s.resync_snaps),
                    static_cast<unsigned long long>(s.skipped_ticks), static_cast<unsigned long long>(s.reconcile_skipped), static_cast<unsigned long long>(s.ticks_unsent), s.clock_error_ticks, static_cast<unsigned long long>(s.clock_placements), s.clock_margin_ticks, static_cast<unsigned long long>(s.step_pairs),
                    s.clock_locked ? "locked" : "not locked", static_cast<unsigned long long>(s.clock_unlocked_frames), s.clock_placement_ticks,
                    static_cast<unsigned long long>(s.timelines), static_cast<unsigned long long>(s.snapshots_of_old_timeline));
        if (corrections) std::printf("%s", correction_table_text(c.correction_fields()).c_str());
    }
}

void print_server(const ServerReplication& r, bool json) {
    const ServerStats& s = r.stats();
    if (json) {
        std::printf("{\"ticks\":%llu,\"connections\":%llu,\"in_game\":%llu,\"ghosts\":%llu,\"snapshots\":%llu,\"snapshot_bytes\":%llu,\"bodies_encoded\":%llu,\"bodies_shared\":%llu,"
                    "\"keyframes\":%llu,\"inputs_applied\":%llu,\"inputs_missing\":%llu,\"inputs_neutral\":%llu,\"inputs_late\":%llu,\"inputs_refused\":%llu,\"inputs_invalid\":%llu,\"commands_dropped\":%llu,\"events_sent\":%llu,\"events_received\":%llu,\"events_refused\":%llu,\"events_overflow_closed\":%llu,"
                    "\"events_held\":%llu,\"events_released\":%llu,\"events_dropped\":%llu,\"held_overflow_dropped\":%llu,\"held_overflow_closed\":%llu,\"held_bytes_max\":%llu,\"rest_repeats\":%llu,\"timelines\":%llu,\"commands_of_old_timeline\":%llu,\"interest_mean\":%.1f,\"types\":[",
                    static_cast<unsigned long long>(s.ticks), static_cast<unsigned long long>(s.connections), static_cast<unsigned long long>(s.in_game),
                    static_cast<unsigned long long>(s.ghosts), static_cast<unsigned long long>(s.snapshots), static_cast<unsigned long long>(s.snapshot_bytes),
                    static_cast<unsigned long long>(s.encoded_bodies), static_cast<unsigned long long>(s.shared_bodies), static_cast<unsigned long long>(s.keyframes),
                    static_cast<unsigned long long>(s.inputs_applied), static_cast<unsigned long long>(s.inputs_missing), static_cast<unsigned long long>(s.inputs_neutral), static_cast<unsigned long long>(s.inputs_late),
                    static_cast<unsigned long long>(s.inputs_refused), static_cast<unsigned long long>(s.inputs_invalid), static_cast<unsigned long long>(s.commands_dropped), static_cast<unsigned long long>(s.events_sent), static_cast<unsigned long long>(s.events_received),
                    static_cast<unsigned long long>(s.events_refused), static_cast<unsigned long long>(s.events_overflow_closed),
                    static_cast<unsigned long long>(s.events_held), static_cast<unsigned long long>(s.events_released), static_cast<unsigned long long>(s.events_dropped),
                    static_cast<unsigned long long>(s.held_overflow_dropped), static_cast<unsigned long long>(s.held_overflow_closed), static_cast<unsigned long long>(s.held_bytes_max), static_cast<unsigned long long>(s.rest_repeats),
                    static_cast<unsigned long long>(s.timelines), static_cast<unsigned long long>(s.commands_of_old_timeline), s.interest_mean);
        const std::vector<GhostTypeStats> types = r.type_stats();
        for (std::size_t i = 0; i < types.size(); ++i)
            std::printf("%s{\"name\":\"%s\",\"ghosts\":%llu,\"bytes\":%llu,\"kbps\":%.1f}", i == 0 ? "" : ",", types[i].name.c_str(), static_cast<unsigned long long>(types[i].ghosts),
                        static_cast<unsigned long long>(types[i].bytes), types[i].kbps);
        std::printf("]}");
        return;
    }
    std::printf("server: %llu ticks, %llu connections (%llu in game), %llu ghosts, %llu snapshots (%llu bytes), bodies %llu encoded and %llu shared, %llu keyframes, "
                "inputs %llu applied %llu missing (%llu neutral) %llu late %llu refused %llu invalid, %llu commands dropped, events %llu out %llu in (%llu refused, %llu connections closed past the per-tick bound), "
                "before admission %llu held %llu released %llu dropped (%llu past a full hold, %llu connections closed for too many admission events, at most %llu bytes held), %llu rest repeats, %llu timelines started (%llu older commands dropped), interest %.1f ghosts\n",
                static_cast<unsigned long long>(s.ticks), static_cast<unsigned long long>(s.connections), static_cast<unsigned long long>(s.in_game),
                static_cast<unsigned long long>(s.ghosts), static_cast<unsigned long long>(s.snapshots), static_cast<unsigned long long>(s.snapshot_bytes),
                static_cast<unsigned long long>(s.encoded_bodies), static_cast<unsigned long long>(s.shared_bodies), static_cast<unsigned long long>(s.keyframes),
                static_cast<unsigned long long>(s.inputs_applied), static_cast<unsigned long long>(s.inputs_missing), static_cast<unsigned long long>(s.inputs_neutral), static_cast<unsigned long long>(s.inputs_late),
                static_cast<unsigned long long>(s.inputs_refused), static_cast<unsigned long long>(s.inputs_invalid), static_cast<unsigned long long>(s.commands_dropped), static_cast<unsigned long long>(s.events_sent), static_cast<unsigned long long>(s.events_received),
                static_cast<unsigned long long>(s.events_refused), static_cast<unsigned long long>(s.events_overflow_closed),
                static_cast<unsigned long long>(s.events_held), static_cast<unsigned long long>(s.events_released), static_cast<unsigned long long>(s.events_dropped),
                static_cast<unsigned long long>(s.held_overflow_dropped), static_cast<unsigned long long>(s.held_overflow_closed), static_cast<unsigned long long>(s.held_bytes_max), static_cast<unsigned long long>(s.rest_repeats),
                static_cast<unsigned long long>(s.timelines), static_cast<unsigned long long>(s.commands_of_old_timeline), s.interest_mean);
    for (const GhostTypeStats& t : r.type_stats())
        std::printf("  type %s: %llu ghosts, %llu bytes sent, %.1f kbit/s\n", t.name.c_str(), static_cast<unsigned long long>(t.ghosts), static_cast<unsigned long long>(t.bytes), t.kbps);
}

// --websocket and --webtransport with what their listeners check and present
bool web_listening(const Args& args, WebListening& out, std::string& error) {
    const auto port = [&](std::string_view name, std::optional<std::uint16_t>& to) {
        std::uint16_t n = 0;
        if (!args.flag(name)) return true;
        if (args.value(name).empty() || !args.number(name, n)) {
            error = std::string(name) + " takes a port, 0 for any free one";
            return false;
        }
        to = n;
        return true;
    };
    for (const std::string_view h : args.values("--web-host")) out.options.hosts.emplace_back(h);
    for (const std::string_view o : args.values("--web-origin")) out.options.origins.emplace_back(o);
    for (const std::string_view p : args.values("--web-proxy")) out.options.proxies.emplace_back(p);
    out.websocket_bind = std::string(args.value("--websocket-bind", out.websocket_bind));
    out.options.certificate = std::string(args.value("--cert"));
    out.options.certificate_key = std::string(args.value("--cert-key"));
    return port("--websocket", out.websocket) && port("--webtransport", out.webtransport);
}

// The sea as one number, for a comparison between processes (manual 27, "The state line").
void print_state(Session& session) {
    const SeaDigest d = sea_digest(session);
    std::printf("state %016llx ghosts %u%s\n", static_cast<unsigned long long>(d.hash), d.ghosts, session.client() == nullptr ? "" : d.predicted_close ? " predicted close" : " predicted apart");
    std::fflush(stdout);
}

int cmd_host(const Args& args) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "host";
    SeaRules rules;
    double seconds = 0;
    std::uint32_t key_id = net::kDefaultTokenKeyId;
    if (!args.number("--hz", so.hz) || !args.number("--npcs", rules.npcs) || !args.number("--area", rules.area) || !args.number("--radius", so.server.enter_radius) ||
        !args.number("--max-clients", so.max_clients) || !args.number("--seconds", seconds) || !args.number("--key-id", key_id) || !args.number("--stop-at", rules.stop_at))
        return fail("net session host: bad number");
    if (std::string error; !web_listening(args, so.web, error)) return fail("net session host: " + error);
    so.server.leave_radius = so.server.enter_radius * 1.2f;
    if (so.server.enter_radius > 0) so.server.cell_size = so.server.enter_radius;
    net::Address bind;
    if (!net::parse_address(args.value("--bind", "0.0.0.0:40100"), bind)) return fail("net session host: bad --bind address");
    if (!args.value("--key").empty()) {
        net::Key key{};
        const platform::WipeOnExit wipe_key(key.data(), key.size());
        if (std::string error; !token_key(args.value("--key"), "net session host", key, error)) return fail(error);
        so.token_keys.push_back({static_cast<std::uint8_t>(key_id), key});
    }
    for (const std::string_view p : args.values("--public")) {
        net::Address a;
        if (!net::parse_address(p, a)) return fail("net session host: bad --public address");
        so.public_addresses.push_back(a);
    }
    if (args.flag("--lan")) {
        so.lan = true;
        so.lan_config.name = std::string(args.value("--lan", "JAGE Engine game"));
        if (!args.number("--join-code", so.lan_config.join_code) || !args.number("--discovery-port", so.lan_config.discovery_port)) return fail("net session host: bad number");
    }
    Session session(std::move(so));
    std::string error;
    if (!session.listen(bind, error)) return fail("net session host: " + error);
    install_sea(session, rules);
    const net::Address listening = session.listen_address();
    std::printf("listening on %s\n", net::to_string(listening).c_str());
    for (const std::string& endpoint : session.web_endpoints()) std::printf("listening for pages on %s\n", endpoint.c_str());
    if (session.options().lan) std::printf("lan join code %06u, discovery port %u\n", session.lan()->join_code(), session.lan()->discovery_port());
    std::fflush(stdout);
    if (!args.value("--port-file").empty()) {
        const std::string port = std::to_string(listening.port);
        (void)platform::write_file(std::string(args.value("--port-file")), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(port.data()), port.size()));
    }
    const std::int64_t start = platform::monotonic_ns();
    std::int64_t last = start;
    const bool json = args.flag("--json");
    while (seconds <= 0 || platform::monotonic_ns() - start < static_cast<std::int64_t>(seconds * 1e9)) {
        session.update();
        const std::int64_t now = platform::monotonic_ns();
        if (!json && now - last >= 1'000'000'000) {
            last = now;
            const ServerStats& s = session.server()->stats();
            std::printf("t=%.0fs connections %llu in game %llu ghosts %llu snapshots %llu bytes %llu\n", static_cast<double>(now - start) / 1e9,
                        static_cast<unsigned long long>(s.connections), static_cast<unsigned long long>(s.in_game), static_cast<unsigned long long>(s.ghosts),
                        static_cast<unsigned long long>(s.snapshots), static_cast<unsigned long long>(s.snapshot_bytes));
            std::fflush(stdout);
            if (rules.stop_at != 0) print_state(session);
        }
        platform::sleep_ns(1'000'000);
    }
    print_server(*session.server(), json);
    if (json) std::printf("\n");
    return 0;
}

int cmd_join(const Args& args) {
    SessionOptions so;
    so.role = args.flag("--thin") ? NetRole::ThinClient : NetRole::Client;
    so.name = "join";
    double seconds = 10;
    std::uint32_t key_id = net::kDefaultTokenKeyId, timeout = 10;  // timeout: the silence the issued token ends the connection after
    std::uint64_t client_id = 0;
    SeaRules rules;
    if (!args.number("--stop-at", rules.stop_at) || !args.number("--hz", so.hz) || !args.number("--seconds", seconds) || !args.number("--key-id", key_id) || !args.number("--client-id", client_id) || !args.number("--timeout", timeout) ||
        timeout == 0)
        return fail("net session join: bad number");
    if (client_id == 0) client_id = net::random_u64() >> 1;
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    const platform::WipeOnExit wipe_token(token.data(), token.size());
    const bool web = jage::net::is_web_endpoint(args.positional());
    if (args.flag("--lan")) {
        std::uint32_t code = 0;
        std::uint16_t port = net::kLanDiscoveryPort;
        if (!args.number("--join-code", code) || !args.number("--discovery-port", port)) return fail("net session join: bad number");
        std::vector<net::Address> extra;
        net::Address direct;
        if (!args.positional().empty() && net::parse_address(args.positional(), direct)) extra.push_back(direct);
        const std::vector<net::LanGame> games = net::lan_discover(so.protocol_id, 1500, port, extra);
        if (games.empty()) return std::printf("no LAN game answered\n"), 1;
        if (!net::lan_join(games.front(), so.protocol_id, code, port, token)) return std::printf("the LAN host refused the join code\n"), 1;
    } else if (!args.value("--token").empty()) {
        std::vector<std::uint8_t> bytes;
        const platform::WipeOnExit wipe_bytes(bytes);
        if (std::string error; !platform::read_key_material("net session join: --token", args.value("--token"), net::kConnectTokenBytes, bytes, error)) return fail(error);
        if (bytes.size() != net::kConnectTokenBytes) return fail("net session join: --token needs a 1024-byte token file");
        std::copy(bytes.begin(), bytes.end(), token.begin());
    } else {
        net::Address server;
        if (web) return fail("net session join: a web endpoint takes --token <file>, a ticket that names the server's UDP address (jage net token)");
        if (!net::parse_address(args.positional(), server)) return fail("net session join: <addr:port> required");
        net::Key key{};
        const platform::WipeOnExit wipe_key(key.data(), key.size());
        if (args.value("--key").empty()) return fail("net session join: give --key env:<variable>|file:<path>, --token or --lan");
        if (std::string error; !token_key(args.value("--key"), "net session join", key, error)) return fail(error);
        net::TokenRequest req;
        req.protocol_id = so.protocol_id;
        req.client_id = client_id;
        req.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        req.servers = std::span<const net::Address>(&server, 1);
        req.key_id = static_cast<std::uint8_t>(key_id);
        req.timeout_seconds = timeout;
        req.expire_seconds = std::max(req.expire_seconds, timeout);  // a token that expires before the join budget ends cuts it short
        if (!net::issue_connect_token(key, req, token)) return fail("net session join: cannot issue a token");
    }
    so.client.correction_log = args.flag("--correction-log");
    Session session(std::move(so));
    install_sea(session, rules);
    std::string error;
    net::SimProfile profile;
    const std::string_view profile_name = args.value("--profile", "none");
    if (!net::sim_profile(profile_name, profile)) return fail("net session join: unknown --profile (jage net profiles)");
    if (web) {
        if (profile_name != "none") return fail("net session join: --profile shapes UDP, not a web endpoint");
        if (!session.connect_web(args.positional(), token, error)) return fail("net session join: " + error);
    } else if (profile_name != "none") {
        auto udp = std::make_unique<net::UdpLink>();
        if (!udp->open(net::Address::ipv4(0, 0, 0, 0, 0))) return fail("net session join: cannot open a UDP socket");
        auto link = std::make_unique<detail::OwnedSimulatedLink>(std::move(udp), profile, profile, client_id, std::function<std::int64_t()>{});
        if (!session.connect(token, std::move(link))) return fail("net session join: the token does not suit this client");
    } else if (!session.connect_udp(token, error)) {
        return fail("net session join: " + error);
    }
    const ClientReplication& c = *session.client();
    const bool until_synchronised = args.flag("--until-synchronised");  // --seconds is then the cap
    const std::int64_t start = platform::monotonic_ns();
    std::int64_t last = start;
    while (platform::monotonic_ns() - start < static_cast<std::int64_t>(seconds * 1e9)) {
        session.update();
        if (until_synchronised && c.synchronised() && c.stats().ghosts > 0) break;
        if (const std::int64_t now = platform::monotonic_ns(); rules.stop_at != 0 && c.synchronised() && now - last >= 1'000'000'000) {
            last = now;
            print_state(session);
        }
        platform::sleep_ns(1'000'000);
    }
    const bool json = args.flag("--json");
    print_client("join", c, json, true, args.flag("--corrections"));
    if (json) std::printf("\n");
    const bool ok = c.synchronised() && c.stats().ghosts > 0;
    session.disconnect();
    for (int i = 0; i < 50; ++i) {
        session.update();
        platform::sleep_ns(2'000'000);
    }
    return ok ? 0 : 1;
}

// The view's options of bench and play; `wanted` is false when none of its outputs is asked.
bool view_options(const Args& args, ViewOptions& v, bool& wanted, std::string& error) {
    v.window = args.flag("--view");
    v.capture = std::string(args.value("--capture"));
    v.record = std::string(args.value("--record"));
    v.csv = std::string(args.value("--view-csv"));
    v.camera_script = std::string(args.value("--camera-script"));
    v.overlay = !args.flag("--no-overlay");
    wanted = v.window || !v.capture.empty() || !v.record.empty() || !v.csv.empty();
    if (const std::string_view size = args.value("--view-size"); !size.empty()) {
        const std::size_t x = size.find('x');
        std::uint32_t w = 0, h = 0;
        const bool read = x != std::string_view::npos && std::from_chars(size.data(), size.data() + x, w).ec == std::errc() &&
                          std::from_chars(size.data() + x + 1, size.data() + size.size(), h).ec == std::errc();
        if (!read || w < 64 || h < 64 || w > 8192 || h > 8192 || w % 2 != 0 || h % 2 != 0) {
            error = "--view-size takes WxH, even, 64 to 8192";
            return false;
        }
        v.width = w;
        v.height = h;
    }
    if (!args.number("--view-fps", v.fps) || !args.number("--view-from", v.from) || !args.number("--view-seconds", v.seconds) || !args.number("--focus", v.focus)) {
        error = "bad number of a view option";
        return false;
    }
    if (v.fps == 0 || v.fps > 120 || v.from < 0 || v.seconds < 0) {
        error = "--view-fps takes 1 to 120, --view-from and --view-seconds 0 or more";
        return false;
    }
    if (const std::string_view cam = args.value("--camera"); !cam.empty() && !view_camera_from(cam, v.camera)) {
        error = "--camera takes orbit, top or follow";
        return false;
    }
    if (!wanted) {
        for (const std::string_view option : {"--camera", "--camera-script", "--view-size", "--view-fps", "--view-from", "--view-seconds", "--focus"})
            if (!args.value(option).empty()) error = std::string(option) + " needs --view, --capture, --record or --view-csv";
        if (args.flag("--no-overlay")) error = "--no-overlay needs --view, --capture, --record or --view-csv";
    }
    return error.empty();
}

// The view's report as a JSON object: what it drew, its cost on the run's thread, its warnings, and whether it ended the run.
std::string view_json(const ViewReport& v, bool stopped) {
    char b[512];
    std::snprintf(b, sizeof b,
                  "{\"frames\":%llu,\"ticks\":%llu,\"captured\":%llu,\"recorded\":%llu,\"missed\":%llu,\"frame_ms_mean\":%.3f,\"frame_ms_max\":%.3f,\"warnings\":%u,\"stopped\":%s}",
                  static_cast<unsigned long long>(v.frames), static_cast<unsigned long long>(v.ticks), static_cast<unsigned long long>(v.captured),
                  static_cast<unsigned long long>(v.recorded), static_cast<unsigned long long>(v.missed), v.frame_ms_mean, v.frame_ms_max, v.warnings, stopped ? "true" : "false");
    return b;
}

void print_view(const ViewReport& v, bool json) {
    if (json) return;
    std::printf("view: %llu frames over %llu ticks, %llu captured, %llu recorded (%llu slots missed), %.2f ms per frame (max %.2f), %u warnings\n",
                static_cast<unsigned long long>(v.frames), static_cast<unsigned long long>(v.ticks), static_cast<unsigned long long>(v.captured), static_cast<unsigned long long>(v.recorded),
                static_cast<unsigned long long>(v.missed), v.frame_ms_mean, v.frame_ms_max, v.warnings);
}

int cmd_play(const Args& args) {
    LocalHostOptions o;
    SeaRules rules;
    rules.npcs = 20;
    double seconds = 12;
    if (!args.number("--clients", o.clients) || !args.number("--npcs", rules.npcs) || !args.number("--hz", o.hz) || !args.number("--seconds", seconds))
        return fail("net session play: bad number");
    o.profile = std::string(args.value("--profile", "d21"));
    net::SimProfile check;
    if (!net::sim_profile(o.profile, check)) return fail("net session play: unknown --profile (jage net profiles)");
    o.thin = args.flag("--thin");
    o.client.correction_log = args.flag("--correction-log");
    if (const std::string_view origin_arg = args.value("--origin"); !origin_arg.empty()) {
        double p[3]{};
        if (!parse_origin(origin_arg, p)) return fail("net session play: --origin expects <x,y,z>");
        rules.has_origin = true;
        rules.origin = {p[0], p[1], p[2]};
        o.server.world_space = scene::WorldSpace::Flat;
    }
    // everything settles four seconds before the end, so the clients can be compared with the server bit for bit
    rules.stop_at = static_cast<std::uint32_t>(std::max(1.0, seconds - 4) * o.hz);
    std::int64_t now = 0;
    o.clock = [&now] { return now; };
    o.setup = [&rules](Session& s) { install_sea(s, rules); };
    ViewOptions vo;
    bool view = false;
    std::string error;
    if (!view_options(args, vo, view, error)) return fail("net session play: " + error);
    if (!args.value("--out").empty() && !args.flag("--world-hash")) return fail("net session play: --out writes world-hashes.csv and needs --world-hash");
    vo.clients = o.clients;
    vo.npcs = rules.npcs;
    vo.area = rules.area;
    vo.centre = rules.origin;
    vo.radius = o.server.enter_radius;
    std::unique_ptr<SessionViewer> viewer;
    if (view && !(viewer = make_viewer(vo, error))) return fail("net session play: the view: " + error);
    LocalHost host(o);
    const bool hashing = args.flag("--world-hash");
    std::unique_ptr<WorldHasher> hasher = hashing ? std::make_unique<WorldHasher>(host) : nullptr;
    std::vector<std::uint64_t> hashes;
    SecondMeter meter;
    ViewTick vt;
    vt.hz = o.hz;
    vt.measured = true;
    std::uint64_t last_tick = host.server().server()->stats().ticks;
    const std::int64_t frame = 1'000'000'000 / 60;
    bool stopped = false;
    while (now < static_cast<std::int64_t>(seconds * 1e9)) {
        now += frame;
        if (!viewer && !hasher) {
            host.update(now);
            continue;
        }
        // LocalHost::update's order, the server's part timed for the view
        for (std::size_t i = 0; i < host.client_count(); ++i) host.client(i).update(now);
        const std::int64_t s0 = platform::monotonic_ns();
        host.update_server(now);
        vt.server_ms = static_cast<double>(platform::monotonic_ns() - s0) / 1e6;
        const std::uint64_t ticks = host.server().server()->stats().ticks;
        if (ticks == last_tick) continue;
        last_tick = ticks;
        vt.tick = ticks;
        (void)meter.tick(host, o.hz, vt);
        if (hasher) hashes.push_back(hasher->hash());
        if (viewer && !viewer->tick(host, vt)) {
            stopped = true;
            break;
        }
    }
    const bool json = args.flag("--json");
    ViewReport vr;
    if (viewer) {
        vr = viewer->finish();
        print_view(vr, json);
        if (!vr.error.empty()) return fail("net session play: the view: " + vr.error);
    }
    std::string world_sequence;
    if (hasher) {
        core::Sha256Stream stream;
        for (const std::uint64_t h : hashes) stream.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&h), sizeof h));
        world_sequence = stream.finish().hex();
        if (!json) std::printf("world sequence %s over %zu ticks\n", world_sequence.c_str(), hashes.size());
        if (const std::string_view out = args.value("--out"); !out.empty() && !write_world_hashes(std::string(out), {hashes}, error)) return fail("net session play: " + error);
    }
    bool all = true;
    if (json) std::printf("{\"server\":");
    print_server(*host.server().server(), json);
    if (json) std::printf(",\"clients\":[");
    for (std::size_t i = 0; i < host.client_count(); ++i) {
        std::string why;
        const bool same = sea_matches(host.server(), host.client(i), why);
        all = all && same;
        print_client(host.client(i).name().c_str(), *host.client(i).client(), json, i + 1 == host.client_count(), args.flag("--corrections"));
        if (!same && !json) std::printf("  differs from the server: %s\n", why.c_str());
    }
    if (json) {
        std::printf("],\"match\":%s", all ? "true" : "false");
        if (hasher) std::printf(",\"world_sequence\":\"%s\",\"world_ticks\":%zu", world_sequence.c_str(), hashes.size());
        if (viewer) std::printf(",\"view\":%s", view_json(vr, stopped).c_str());
        std::printf("}\n");
    }
    else std::printf("%s\n", all ? "every client holds the server's state" : "a client differs from the server");
    return all ? 0 : 1;
}

int cmd_bench(const Args& args) {
    BenchOptions o;
    o.authority = args.value("--authority", "off");
    if (!args.number("--clients", o.clients) || !args.number("--npcs", o.npcs) || !args.number("--hz", o.hz) || !args.number("--seconds", o.seconds) ||
        !args.number("--repeats", o.repeats) || !args.number("--radius", o.radius) || !args.number("--area", o.area) || !args.number("--snapshot-bytes", o.snapshot_bytes) ||
        !args.number("--budget-kbps", o.budget_kbps) || !args.number("--seed", o.seed) || !args.number("--push-every", o.push_every) || !args.number("--workers", o.workers))
        return fail("net session bench: bad number");
    if (o.workers > jobs::kMaxWorkers) return fail("net session bench: --workers is 0 to " + std::to_string(jobs::kMaxWorkers));
    o.profile = std::string(args.value("--profile", "d21"));
    net::SimProfile check;
    if (!net::sim_profile(o.profile, check)) return fail("net session bench: unknown --profile (jage net profiles)");
    o.out = std::string(args.value("--out"));
    o.world = std::string(args.value("--world"));
    o.interest_hash = args.flag("--interest-hash");
    o.wire_hash = args.flag("--wire-hash");
    o.predict = args.flag("--predict");
    o.scene = std::string(args.value("--scene", "sea"));
    if (const std::string_view origin_arg = args.value("--origin"); !origin_arg.empty()) {
        if (!parse_origin(origin_arg, o.origin)) return fail("net session bench: --origin expects <x,y,z>");
        o.has_origin = true;
    }
    o.world_hash = args.flag("--world-hash");
    ViewOptions vo;
    bool view = false;
    std::string error;
    if (!view_options(args, vo, view, error)) return fail("net session bench: " + error);
    vo.clients = o.clients;
    vo.npcs = o.npcs;
    vo.scene = o.scene;
    vo.area = o.area;
    vo.radius = o.radius;
    vo.centre = {o.origin[0], o.origin[1], o.origin[2]};
    std::unique_ptr<SessionViewer> viewer;
    if (view && !(viewer = make_viewer(vo, error))) return fail("net session bench: the view: " + error);
    o.viewer = viewer.get();
    const BenchReport r = run_bench(o);
    ViewReport vr;
    if (viewer) vr = viewer->finish();
    if (!r.ok) return fail("net session bench: " + r.error);
    if (!vr.error.empty()) return fail("net session bench: the view: " + vr.error);
    if (args.flag("--json")) {
        std::string j = bench_json(r);
        while (!j.empty() && (j.back() == '\n' || j.back() == ' ')) j.pop_back();
        if (viewer && !j.empty() && j.back() == '}') {
            j.pop_back();
            j += ",\"view\":" + view_json(vr, r.stopped) + "}";
        }
        std::printf("%s\n", j.c_str());
        return 0;
    }
    std::printf("bench: %s scene, %u clients, %u NPCs, %u Hz, %.0f s x %zu, profile %s, interest radius %.0f m, %s interest\n", o.scene.c_str(), o.clients, o.npcs, o.hz, o.seconds,
                r.repeats.size(), o.profile.c_str(), static_cast<double>(o.radius), r.repeats.empty() ? "no" : r.repeats[0].interest.c_str());
    for (std::size_t i = 0; i < r.repeats.size(); ++i) {
        const BenchRepeat& b = r.repeats[i];
        std::printf("  repeat %zu: server %.3f ms per tick (p50 %.3f, p99 %.3f, max %.3f; replication %.3f), %.1f kbit/s per client (max %.1f), interest %.1f ghosts, "
                    "%.1f bodies shared per encoded, %u connected, %llu ghosts, %.1f s wall\n",
                    i + 1, b.server_ms_mean, b.server_ms_p50, b.server_ms_p99, b.server_ms_max, b.replication_ms, b.kbps_per_client_mean, b.kbps_per_client_max, b.interest_mean, b.shared_ratio,
                    b.connected, static_cast<unsigned long long>(b.ghosts), b.wall_seconds);
        std::printf("  repeat %zu: receive %.3f, capture %.3f, interest %.3f, encode %.3f, queue %.3f, transport %.3f, simulation %.3f ms per tick; %.1f ghost entries walked per snapshot\n",
                    i + 1, b.receive_ms, b.capture_ms, b.interest_ms, b.encode_ms, b.queue_ms, b.transport_ms, b.simulation_ms, b.slot_visits_per_snapshot);
        std::printf("  repeat %zu: snapshots on %u threads, sets %.3f and encoding %.3f ms per tick over every thread, commands read ahead in %.3f\n", i + 1, b.workers, b.sets_cpu_ms,
                    b.encode_cpu_ms, b.parse_ms);
        if (o.authority != "off") std::printf("  movement checks %.4f ms per tick (p50 %.4f, p99 %.4f, max %.4f), %llu violations\n",
                                               b.authority_ms, b.authority_p50, b.authority_p99, b.authority_max, static_cast<unsigned long long>(b.violations));
        if (!b.interest_sequence.empty()) std::printf("  repeat %zu: interest sequence %s\n", i + 1, b.interest_sequence.c_str());
        if (!b.wire_sequence.empty())
            std::printf("  repeat %zu: wire sequence %s, server world %016llx\n", i + 1, b.wire_sequence.c_str(), static_cast<unsigned long long>(b.world_hash));
        if (!b.world_sequence.empty()) std::printf("  repeat %zu: world sequence %s over %zu ticks\n", i + 1, b.world_sequence.c_str(), b.world_hashes.size());
        if (o.predict)
            std::printf("  repeat %zu: %.3f corrections per second and client (busiest %.3f), %llu ticks resimulated\n", i + 1, b.corrections_per_client_s, b.corrections_max_client_s,
                        static_cast<unsigned long long>(b.resimulated_ticks));
    }
    std::printf("load %.2f of one core at %u Hz (budget %.2f ms); about %.0f clients per core at %u NPCs\n", r.load, o.hz, r.budget_ms, r.clients_per_core, o.npcs);
    if (!o.out.empty()) std::printf("wrote %s/bench.json, bench.csv, bench.svg%s\n", o.out.c_str(), o.world_hash ? ", world-hashes.csv" : "");
    if (r.stopped) std::printf("the view ended the run early\n");
    if (viewer) print_view(vr, false);
    return 0;
}

int session_command(std::span<const std::string_view> args) {
    if (args.empty()) return usage_error();
    const Args a{args};
    const std::string_view sub = args[0];
    // every option of the subcommand is known: a typo never runs a five-minute bench with the defaults
    if (const std::string bad = unknown_option(sub, args); !bad.empty()) return fail("net session " + std::string(sub) + ": unknown option " + platform::shown_argument(bad) + " (jage net --help)");
    if (sub == "host") return cmd_host(a);
    if (sub == "join") return cmd_join(a);
    if (sub == "play") return cmd_play(a);
    if (sub == "bench") return cmd_bench(a);
    return usage_error();
}

const schema::Registration g_session_command{[] { net::set_session_command(&session_command); }};

// Two clients behind the D21 profile play the sea for ten simulated seconds and hold the server's state once it settles.
bool probe_replication() {
    LocalHostOptions o;
    SeaRules rules;
    rules.npcs = 12;
    rules.stop_at = 6 * 30;
    o.profile = "d21";
    std::int64_t now = 0;
    o.clock = [&now] { return now; };
    o.setup = [&rules](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    while (now < 10'000'000'000) {
        now += 1'000'000'000 / 60;
        host.update(now);
    }
    std::string why;
    for (std::size_t i = 0; i < host.client_count(); ++i)
        if (!sea_matches(host.server(), host.client(i), why)) {
            core::emit(core::Severity::Error, "net", "net.replication: " + why);
            return false;
        }
    return true;
}
bool probe_authority() {
    BenchOptions o;
    o.clients = 1;
    o.npcs = 0;
    o.seconds = 1;
    o.repeats = 1;
    o.profile = "none";
    o.authority = "cheat";
    const auto report = run_bench(o);
    return report.ok && !report.repeats.empty() && report.repeats.front().violations == o.hz;
}
JAGE_TEST_SCENE_PROBE("replication/authority", "net", &probe_authority);
JAGE_TEST_SCENE_PROBE("net.replication", "net", &probe_replication);

}  // namespace
}  // namespace jage::replication
