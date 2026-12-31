// `jage net`: host, connect, token, simulate, load, stats and profiles; the MCP twin is the tool cli.net.
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "jage/net/web_link.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/net/crypto.hpp"
#include "jage/net/host.hpp"
#include "jage/net/load.hpp"
#include "jage/net/quic.hpp"
#include "jage/net/simulator.hpp"
#include "jage/net/transport.hpp"
#include "jage/net/websocket.hpp"
#include "jage/net/webtransport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::net {
namespace {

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
                if (i + 1 < a.size() && !a[i + 1].starts_with("--") && a[i] != "--json" && a[i] != "--no-echo" && a[i] != "--lan") ++i;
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
            const std::string text(v);  // floating from_chars needs macOS 26
            char* end = nullptr;
            out = static_cast<T>(std::strtod(text.c_str(), &end));
            return end == text.c_str() + text.size();
        } else {
            const auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), out);
            return ec == std::errc() && p == v.data() + v.size();
        }
    }
};

int fail(std::string_view message) {
    core::emit(core::Severity::Error, "net", message);
    return 2;
}

bool parse_key(std::string_view hex, Key& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto [p, ec] = std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, out[i], 16);
        if (ec != std::errc() || p != hex.data() + 2 * i + 2) return false;
    }
    return true;
}

// --key: the token key's 64 hex digits from env:<VARIABLE> or file:<path>; false with an empty error when --key is not given
bool token_key(const Args& args, std::string_view command, Key& key, std::string& error) {
    error.clear();
    const std::string_view source = args.value("--key");
    if (source.empty()) return false;
    const std::string option = std::string(command) + ": --key";
    std::string hex;
    const platform::WipeOnExit wipe_hex(hex);
    if (!platform::read_secret(option, source, hex, error)) return false;
    if (!parse_key(hex, key)) { error = option + " names 64 hex digits"; return false; }
    return true;
}

std::int64_t now_ns() { return platform::monotonic_ns(); }

void print_stats_line(const char* who, const ConnectionStats& s) {
    std::printf("%s rtt %.2f ms (var %.2f) loss %.4f cwnd %llu sent %llu packets %llu bytes received %llu packets resent %llu congestion %llu send %.1f kbps receive %.1f kbps\n", who,
                s.rtt_ms, s.rtt_var_ms, s.loss, static_cast<unsigned long long>(s.cwnd_bytes), static_cast<unsigned long long>(s.packets_sent),
                static_cast<unsigned long long>(s.bytes_sent), static_cast<unsigned long long>(s.packets_received), static_cast<unsigned long long>(s.messages_resent),
                static_cast<unsigned long long>(s.congestion_events), s.send_kbps, s.receive_kbps);
}

int cmd_host(const Args& args) {
    Address bind;
    if (!parse_address(args.value("--bind", "0.0.0.0:40000"), bind)) return fail("net host: bad --bind address");
    std::uint32_t max_clients = 64, key_id = kDefaultTokenKeyId;
    double seconds = 0;
    if (!args.number("--max-clients", max_clients) || !args.number("--seconds", seconds) || !args.number("--key-id", key_id)) return fail("net host: bad number");
    const bool echo = !args.flag("--no-echo");
    LanHost lan;
    UdpLink link;
    std::unique_ptr<Server> owned;
    Server* server = nullptr;
    if (args.flag("--lan")) {
        LanHostConfig lc;
        lc.name = std::string(args.value("--lan", "JAGE Engine game"));
        lc.bind = bind;
        lc.max_clients = max_clients;
        if (!args.number("--join-code", lc.join_code) || !args.number("--discovery-port", lc.discovery_port)) return fail("net host: bad number");
        if (!lan.start(lc)) return fail("net host: cannot bind the game or discovery port");
        server = &lan.server();
        std::printf("lan host \"%s\" on %s, discovery port %u, join code %06u\n", lc.name.c_str(), to_string(lan.game_address()).c_str(), lan.discovery_port(), lan.join_code());
    } else {
        Key key{};
        const platform::WipeOnExit wipe_key(key.data(), key.size());
        if (std::string error; !token_key(args, "net host", key, error))
            return fail(error.empty() ? "net host: --key env:<variable>|file:<path> names the token key the account service shares" : error);
        if (!link.open(bind)) return fail("net host: cannot bind " + to_string(bind));
        ServerConfig sc;
        sc.token_keys = {{static_cast<std::uint8_t>(key_id), key}};
        sc.max_clients = max_clients;
        for (std::string_view p : args.values("--public")) {
            Address a;
            if (!parse_address(p, a)) return fail("net host: bad --public address");
            sc.public_addresses.push_back(a);
        }
        if (sc.public_addresses.empty()) sc.public_addresses.push_back(link.local_address());
        owned = std::make_unique<Server>(std::move(sc));
        owned->add_link(link);
        server = owned.get();
        std::printf("host on %s, max %u clients\n", to_string(link.local_address()).c_str(), max_clients);
    }
    // browsers: WebSocket and WebTransport links beside UDP, the same server and the same tokens
    jage::net::WebListener websocket, webtransport;
    jage::net::WebListenerOptions web;
    std::uint16_t ws_port = 0, wt_port = 0;
    for (const std::string_view option : {"--websocket", "--webtransport"})
        if (args.flag(option) && args.value(option).empty()) return fail("net host: " + std::string(option) + " takes a port, 0 for any free one");
    if (!args.number("--websocket", ws_port) || !args.number("--webtransport", wt_port)) return fail("net host: bad port");
    Address inner;
    if (!parse_address(std::string(args.value("--websocket-bind", "127.0.0.1")) + ":0", inner)) return fail("net host: bad --websocket-bind address");
    for (const std::string_view h : args.values("--web-host")) web.hosts.emplace_back(h);
    for (const std::string_view o : args.values("--web-origin")) web.origins.emplace_back(o);
    for (const std::string_view p : args.values("--web-proxy")) web.proxies.emplace_back(p);
    web.max_clients = max_clients;
    web.certificate = std::string(args.value("--cert"));
    web.certificate_key = std::string(args.value("--cert-key"));
    const auto listen_web = [&](bool over_webtransport, Address at, std::uint16_t port, jage::net::WebListener& out) {
        at.port = port;
        std::string error;
        if (over_webtransport ? jage::net::listen_webtransport(at, web, out, error) : jage::net::listen_websocket(at, web, out, error)) {
            server->add_link(*out.link);
            return true;
        }
        (void)fail("net host: " + error);
        return false;
    };
    if (args.flag("--websocket")) {
        if (!listen_web(false, inner, ws_port, websocket)) return 2;
        inner.port = websocket.port;
        std::printf("websocket on ws://%s/jage\n", to_string(inner).c_str());
    }
    if (args.flag("--webtransport")) {
        if (!listen_web(true, bind, wt_port, webtransport)) return 2;
        bind.port = webtransport.port;
        std::printf("webtransport on https://%s/jage, certificate sha-256 %s\n", to_string(bind).c_str(), webtransport.certificate_sha256.c_str());
    }
    std::fflush(stdout);
    const std::int64_t start = now_ns();
    while (seconds <= 0 || now_ns() - start < static_cast<std::int64_t>(seconds * 1e9)) {
        if (args.flag("--lan")) lan.update(now_ns());
        else server->update(now_ns());
        Event e;
        while (server->poll(e)) {
            if (e.kind == Event::Kind::Connected) std::printf("connected client %u id %llu from %s\n", e.client, static_cast<unsigned long long>(e.client_id), to_string(server->client_address(e.client)).c_str());
            else if (e.kind == Event::Kind::Disconnected) std::printf("disconnected client %u (%.*s)\n", e.client, static_cast<int>(disconnect_reason_name(e.reason).size()), disconnect_reason_name(e.reason).data());
            else if (e.kind == Event::Kind::Message && echo) (void)server->send(e.client, e.channel, e.data);
            std::fflush(stdout);
        }
        platform::sleep_ns(1'000'000);
    }
    const ServerStats& s = server->stats();
    if (args.flag("--json")) {
        std::printf("{\"clients\":%u,\"packets_received\":%llu,\"dropped\":%llu,\"connects\":%llu,\"denied\":%llu,\"timeouts\":%llu,\"migrations\":%llu}\n", server->client_count(),
                    static_cast<unsigned long long>(s.packets_received), static_cast<unsigned long long>(s.packets_dropped), static_cast<unsigned long long>(s.connects),
                    static_cast<unsigned long long>(s.denied), static_cast<unsigned long long>(s.timeouts), static_cast<unsigned long long>(s.migrations));
    } else {
        std::printf("host stats: clients %u packets %llu dropped %llu connects %llu denied %llu timeouts %llu migrations %llu\n", server->client_count(),
                    static_cast<unsigned long long>(s.packets_received), static_cast<unsigned long long>(s.packets_dropped), static_cast<unsigned long long>(s.connects),
                    static_cast<unsigned long long>(s.denied), static_cast<unsigned long long>(s.timeouts), static_cast<unsigned long long>(s.migrations));
    }
    server->shutdown();
    if (args.flag("--lan")) lan.update(now_ns());
    else server->update(now_ns());
    return 0;
}

int cmd_token(const Args& args) {
    Key key{};
    const platform::WipeOnExit wipe_key(key.data(), key.size());
    if (std::string error; !token_key(args, "net token", key, error)) return fail(error.empty() ? "net token: --key env:<variable>|file:<path> is required" : error);
    std::vector<Address> servers;
    for (std::string_view s : args.values("--server")) {
        Address a;
        if (!parse_address(s, a)) return fail("net token: bad --server address");
        servers.push_back(a);
    }
    const std::string out = std::string(args.value("--out"));
    if (servers.empty() || out.empty()) return fail("net token: --server and --out are required");
    TokenRequest r;
    std::uint32_t key_id = kDefaultTokenKeyId;
    TokenClaims claims;
    if (!args.number("--client-id", r.client_id) || !args.number("--expire", r.expire_seconds) || !args.number("--timeout", r.timeout_seconds) || !args.number("--key-id", key_id) ||
        !args.number("--account", claims.account) || !args.number("--character", claims.character) || key_id > 255)
        return fail("net token: bad number");
    if (r.expire_seconds == 0 || r.expire_seconds > kMaxTokenExpireSeconds) return fail("net token: --expire is 1 to " + std::to_string(kMaxTokenExpireSeconds) + " s");
    if (args.flag("--game-master")) claims.flags |= kClaimGameMaster;
    write_claims(claims, r.user_data);
    if (r.client_id == 0) r.client_id = random_u64();
    r.key_id = static_cast<std::uint8_t>(key_id);
    r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    r.servers = servers;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const platform::WipeOnExit wipe_token(token.data(), token.size());
    if (!issue_connect_token(key, r, token)) return fail("net token: cannot issue the token");
    // a token is a credential: the file is its owner's alone from its creation
    if ((platform::exists(out) && !platform::remove_file(out)) || !platform::create_private(out, token)) return fail("net token: cannot write " + out + " as a file of this user's alone");
    std::printf("token for client %llu, account %llu, character %llu%s, key id %u, %zu server(s), expires in %u s: %s\n", static_cast<unsigned long long>(r.client_id),
                static_cast<unsigned long long>(claims.account), static_cast<unsigned long long>(claims.character), (claims.flags & kClaimGameMaster) != 0 ? ", game master" : "", key_id,
                servers.size(), r.expire_seconds, out.c_str());
    return 0;
}

int cmd_connect(const Args& args) {
    std::uint32_t messages = 100, size = 64, channel = 0, rate = 30;
    double seconds = 10;
    std::uint32_t timeout = kSilenceSeconds;  // the connect budget: the token's silence timeout and the QUIC and WebTransport handshakes
    if (!args.number("--messages", messages) || !args.number("--size", size) || !args.number("--channel", channel) || !args.number("--rate", rate) || !args.number("--seconds", seconds) ||
        !args.number("--timeout", timeout) || timeout == 0)
        return fail("net connect: bad number");
    const std::int64_t timeout_ns = static_cast<std::int64_t>(timeout) * 1'000'000'000;
    size = std::max<std::uint32_t>(size, 8);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const platform::WipeOnExit wipe_token(token.data(), token.size());
    Address server;
    if (args.flag("--lan")) {
        std::uint32_t code = 0;
        std::uint16_t port = kLanDiscoveryPort;
        if (!args.number("--join-code", code) || !args.number("--discovery-port", port)) return fail("net connect: bad number");
        std::vector<Address> extra;
        for (std::string_view h : args.values("--host")) {
            Address a;
            if (!parse_address(std::string(h) + ":" + std::to_string(port), a)) return fail("net connect: bad --host");
            extra.push_back(a);
        }
        const std::vector<LanGame> games = lan_discover(Config{}.protocol_id, 1000, port, extra);
        if (games.empty()) return std::printf("no LAN game answered\n"), 1;
        std::printf("found \"%s\" at %s (%u/%u players)\n", games[0].name.c_str(), to_string(games[0].address).c_str(), games[0].players, games[0].max_players);
        if (!lan_join(games[0], Config{}.protocol_id, code, port, token)) return std::printf("the host refused the join code\n"), 1;
    } else if (!args.value("--token").empty()) {
        std::vector<std::uint8_t> bytes;
        const platform::WipeOnExit wipe_bytes(bytes);
        if (std::string error; !platform::read_key_material("net connect: --token", args.value("--token"), kConnectTokenBytes, bytes, error)) return fail(error);
        if (bytes.size() != kConnectTokenBytes) return fail("net connect: --token needs a 1024-byte token file");
        std::copy(bytes.begin(), bytes.end(), token.begin());
    } else {
        Key key{};
        const platform::WipeOnExit wipe_key(key.data(), key.size());
        if (!parse_address(args.positional(), server)) return fail("net connect: <addr:port> required");
        if (std::string error; !token_key(args, "net connect", key, error)) return fail(error.empty() ? "net connect: --key or --token required" : error);
        TokenRequest r;
        std::uint32_t key_id = kDefaultTokenKeyId;
        if (!args.number("--client-id", r.client_id) || !args.number("--key-id", key_id)) return fail("net connect: bad number");
        if (r.client_id == 0) r.client_id = random_u64();
        r.key_id = static_cast<std::uint8_t>(key_id);
        r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        r.timeout_seconds = timeout;
        r.expire_seconds = std::max(r.expire_seconds, timeout);  // a token that expires before the connect budget ends cuts it short
        r.servers = std::span<const Address>(&server, 1);
        if (!issue_connect_token(key, r, token)) return fail("net connect: cannot issue a token");
    }
    ConnectToken parsed;
    if (!parse_connect_token(token, parsed)) return fail("net connect: not a connect token");
    UdpLink udp;
    WebSocketClientLink websocket;
    std::unique_ptr<QuicConnection> quic;
    std::unique_ptr<WebTransportClientLink> webtransport;
    Link* base = &udp;
    Address over;
    if (!args.value("--websocket").empty()) {
        if (!websocket.connect(args.value("--websocket"))) return fail("net connect: the WebSocket upgrade failed");
        base = &websocket;
        over = websocket.server_address();
    } else if (!args.value("--webtransport").empty()) {
        Address at;
        Key pin{};
        if (!parse_address(args.value("--webtransport"), at) || !parse_key(args.value("--cert-sha256"), pin)) return fail("net connect: --webtransport <addr:port> needs --cert-sha256 <64 hex digits>");
        QuicClientConfig qc;
        qc.certificate_hashes = {pin};
        qc.handshake_timeout_ns = timeout_ns;
        std::string error;
        quic = quic_connect(at, qc, now_ns(), error);
        if (!quic) return fail("net connect: " + error);
        WebTransportClientConfig wc;
        wc.handshake_timeout_ns = timeout_ns;
        webtransport = std::make_unique<WebTransportClientLink>(*quic, wc);
        base = webtransport.get();
        over = webtransport->server_address();
    } else {
        Address bind;
        bind.kind = parsed.servers[0].kind == Address::Kind::IPv6 ? Address::Kind::IPv6 : Address::Kind::IPv4;
        if (!udp.open(bind)) return fail("net connect: cannot open a UDP socket");
    }
    SimProfile profile;
    const std::string_view profile_name = args.value("--profile", "none");
    if (!sim_profile(profile_name, profile)) return fail("net connect: unknown --profile (jage net profiles)");
    SimulatedLink sim(*base, profile, profile, 1);
    Client client(sim);
    const std::int64_t start = now_ns();
    if (!client.connect(token, start, over)) return fail("net connect: the token does not match this build's protocol id");
    std::vector<double> rtts;
    std::vector<std::uint8_t> m(size);
    std::uint32_t sent = 0;
    std::int64_t connected_at = 0, next = 0;
    const std::int64_t interval = 1'000'000'000 / std::max<std::uint32_t>(rate, 1);
    while (now_ns() - start < static_cast<std::int64_t>(seconds * 1e9)) {
        const std::int64_t t = now_ns();
        client.update(t);
        Event e;
        while (client.poll(e)) {
            if (e.kind == Event::Kind::Connected) connected_at = t;
            if (e.kind == Event::Kind::Message && e.data.size() >= 8) {
                std::int64_t when = 0;
                std::memcpy(&when, e.data.data(), 8);
                rtts.push_back(static_cast<double>(t - when) / 1e6);
            }
        }
        if (client.state() == ClientState::Disconnected) break;
        if (client.state() == ClientState::Connected && sent < messages && t >= next) {
            std::memcpy(m.data(), &t, 8);
            if (client.send(static_cast<std::uint8_t>(channel), m) == SendResult::Queued) ++sent;
            next = t + interval;
        }
        if (sent == messages && rtts.size() >= messages) break;
        platform::sleep_ns(500'000);
    }
    const ConnectionStats s = client.connection_stats();
    std::sort(rtts.begin(), rtts.end());
    const auto pct = [&](double q) { return rtts.empty() ? 0.0 : rtts[std::min(rtts.size() - 1, static_cast<std::size_t>(q * static_cast<double>(rtts.size())))]; };
    const bool ok = connected_at != 0;
    if (!ok) {
        // where the handshake stood when the budget ended: the client's state and, over WebTransport, the QUIC and CONNECT stages
        std::string where = "client " + std::string(client_state_name(client.state()));
        if (webtransport) {
            static constexpr const char* kStates[] = {"connecting", "open", "closed", "failed"};
            where += std::string(", WebTransport ") + kStates[static_cast<int>(webtransport->state())] + " (status " + std::to_string(webtransport->status()) + "), QUIC " +
                     (quic->established() ? "established" : "not established") + (quic->closed() ? " and closed" : "");
        }
        char text[64];
        std::snprintf(text, sizeof text, "net connect: not connected after %.1f s: ", static_cast<double>(now_ns() - start) / 1e9);
        const std::string cause = connect_attempt_text(client.connect_attempt());
        core::emit(core::Severity::Warning, "net", text + where + (cause.empty() ? std::string() : "; " + cause));
    }
    if (args.flag("--json")) {
        std::printf("{\"connected\":%s,\"handshake_ms\":%.2f,\"sent\":%u,\"echoed\":%zu,\"rtt_p50_ms\":%.3f,\"rtt_p99_ms\":%.3f,\"loss\":%.4f,\"resent\":%llu,\"reason\":\"%.*s\"}\n", ok ? "true" : "false",
                    ok ? static_cast<double>(connected_at - start) / 1e6 : 0.0, sent, rtts.size(), pct(0.5), pct(0.99), s.loss, static_cast<unsigned long long>(s.messages_resent),
                    static_cast<int>(disconnect_reason_name(client.last_reason()).size()), disconnect_reason_name(client.last_reason()).data());
    } else if (ok) {
        std::printf("connected to %s in %.2f ms as client %u\n", to_string(client.server_address()).c_str(), static_cast<double>(connected_at - start) / 1e6, client.client_index());
        std::printf("sent %u, echoed %zu, rtt p50 %.3f ms p99 %.3f ms\n", sent, rtts.size(), pct(0.5), pct(0.99));
        print_stats_line("client", s);
    } else {
        std::printf("not connected: %.*s\n", static_cast<int>(disconnect_reason_name(client.last_reason()).size()), disconnect_reason_name(client.last_reason()).data());
    }
    client.disconnect();
    for (int i = 0; i < 200 && client.state() != ClientState::Disconnected; ++i) {
        client.update(now_ns());
        platform::sleep_ns(1'000'000);
    }
    return ok ? 0 : 1;
}

void print_channel(const char* dir, std::size_t c, const ChannelReport& r, bool json, bool last) {
    static constexpr const char* kNames[3] = {"reliable-ordered", "unreliable-sequenced", "reliable-unordered"};
    if (json) {
        std::printf("{\"direction\":\"%s\",\"channel\":\"%s\",\"sent\":%llu,\"delivered\":%llu,\"duplicates\":%llu,\"out_of_order\":%llu,\"corrupt\":%llu,\"ok\":%s}%s", dir, kNames[c],
                    static_cast<unsigned long long>(r.sent), static_cast<unsigned long long>(r.delivered), static_cast<unsigned long long>(r.duplicates),
                    static_cast<unsigned long long>(r.out_of_order), static_cast<unsigned long long>(r.corrupt), r.ok ? "true" : "false", last ? "" : ",");
    } else {
        std::printf("  %-4s %-20s sent %6llu delivered %6llu duplicates %llu out-of-order %4llu corrupt %llu %s\n", dir, kNames[c], static_cast<unsigned long long>(r.sent),
                    static_cast<unsigned long long>(r.delivered), static_cast<unsigned long long>(r.duplicates), static_cast<unsigned long long>(r.out_of_order),
                    static_cast<unsigned long long>(r.corrupt), r.ok ? "ok" : "FAILED");
    }
}

int cmd_simulate(const Args& args) {
    SimulationRun run;
    const auto link = args.value("--link", "loopback");
    if (link != "steam" && link != "loopback") return fail("net simulate: expected --link steam or loopback");
    run.steam = link == "steam";
    std::uint32_t size = run.max_bytes;
    if (!args.number("--clients", run.clients) || !args.number("--seconds", run.seconds) || !args.number("--rate", run.rate) || !args.number("--size", size) ||
        !args.number("--seed", run.seed) || !args.number("--budget", run.bandwidth_kbps))
        return fail("net simulate: bad number");
    run.max_bytes = std::max<std::uint32_t>(size, 32);
    run.clients = std::clamp<std::uint32_t>(run.clients, 1, 64);
    const std::string_view which = args.value("--profile", "d21");
    std::vector<std::string_view> names;
    if (which == "all") names.assign(sim_profile_names().begin(), sim_profile_names().end());
    else names.push_back(which);
    const bool json = args.flag("--json");
    bool all_ok = true;
    if (json) std::printf("[");
    for (std::size_t n = 0; n < names.size(); ++n) {
        if (!sim_profile(names[n], run.profile)) return fail("net simulate: unknown --profile (jage net profiles)");
        if (!args.number("--latency", run.profile.latency_ms) || !args.number("--jitter", run.profile.jitter_ms) || !args.number("--loss", run.profile.loss) ||
            !args.number("--duplicate", run.profile.duplicate) || !args.number("--reorder", run.profile.reorder) || !args.number("--kbps", run.profile.bandwidth_kbps))
            return fail("net simulate: bad number");
        const SimulationReport r = run_simulation(run);
        all_ok = all_ok && r.ok;
        if (json) {
            std::printf("%s{\"transport\":\"%s\",\"profile\":\"%.*s\",\"ok\":%s,\"connected\":%s,\"seconds\":%.3f,\"rtt_ms\":%.2f,\"packet_loss\":%.4f,\"packets_sent\":%llu,\"resent\":%llu,\"congestion_events\":%llu,"
                        "\"link\":{\"sent\":%llu,\"lost\":%llu,\"duplicated\":%llu,\"reordered\":%llu,\"queue_dropped\":%llu},\"channels\":[",
                        n == 0 ? "" : ",", run.steam ? "steam-fake" : "loopback", static_cast<int>(names[n].size()), names[n].data(), r.ok ? "true" : "false", r.connected ? "true" : "false", r.seconds, r.rtt_ms, r.packet_loss,
                        static_cast<unsigned long long>(r.packets_sent), static_cast<unsigned long long>(r.messages_resent), static_cast<unsigned long long>(r.congestion_events),
                        static_cast<unsigned long long>(r.link.sent), static_cast<unsigned long long>(r.link.lost), static_cast<unsigned long long>(r.link.duplicated),
                        static_cast<unsigned long long>(r.link.reordered), static_cast<unsigned long long>(r.link.queue_dropped));
            for (std::size_t c = 0; c < 3; ++c) print_channel("up", c, r.up[c], true, false);
            for (std::size_t c = 0; c < 3; ++c) print_channel("down", c, r.down[c], true, c == 2);
            std::printf("]}");
        } else {
            std::printf("%s profile %.*s: %s in %.1f s simulated, rtt %.1f ms, packet loss %.2f %%, resent %llu, congestion events %llu, link lost %llu duplicated %llu reordered %llu queue drops %llu\n",
                        run.steam ? "steam-fake" : "loopback", static_cast<int>(names[n].size()), names[n].data(), r.ok ? "ok" : "FAILED", r.seconds, r.rtt_ms, r.packet_loss * 100, static_cast<unsigned long long>(r.messages_resent),
                        static_cast<unsigned long long>(r.congestion_events), static_cast<unsigned long long>(r.link.lost), static_cast<unsigned long long>(r.link.duplicated),
                        static_cast<unsigned long long>(r.link.reordered), static_cast<unsigned long long>(r.link.queue_dropped));
            for (std::size_t c = 0; c < 3; ++c) print_channel("up", c, r.up[c], false, false);
            for (std::size_t c = 0; c < 3; ++c) print_channel("down", c, r.down[c], false, false);
        }
    }
    if (json) std::printf("]\n");
    return all_ok ? 0 : 1;
}

int cmd_load(const Args& args) {
    LoadRun run;
    if (!args.number("--clients", run.clients) || !args.number("--hz", run.hz) || !args.number("--seconds", run.seconds) || !args.number("--snapshot-bytes", run.snapshot_bytes) ||
        !args.number("--input-bytes", run.input_bytes) || !args.number("--event-bytes", run.event_bytes) || !args.number("--event-every", run.event_every) ||
        !args.number("--budget-kbps", run.bandwidth_kbps))
        return fail("net load: bad number");
    if (run.clients < 1 || run.clients > 4096 || run.hz < 1 || run.hz > 240 || run.seconds <= 0 || run.seconds > 3600) return fail("net load: --clients 1 to 4096, --hz 1 to 240, --seconds up to 3600");
    if (run.snapshot_bytes > 256 * 1024 || run.input_bytes > 256 * 1024 || run.event_bytes > 256 * 1024) return fail("net load: a message is at most 262144 bytes");
    run.ipv6 = args.flag("--ipv6");
    const LoadReport r = run_load(run);
    if (args.flag("--json")) {
        std::printf("%s\n", load_json(r).c_str());
    } else {
        std::printf("load: %s, %u of %u clients at %u Hz, connected in %.1f ms; server CPU per tick mean %.1f us, p50 %.1f, p99 %.1f, max %.1f of %.0f us; server sends %.1f kbit/s "
                    "(%.2f per client, %.0f packets/s), receives %.1f kbit/s (%.2f per client, %.0f packets/s); snapshots %llu of %llu, inputs %llu of %llu, events %llu of %llu, "
                    "dropped %llu (%llu while connecting), disconnects %llu%s%s\n",
                    r.ok ? "ok" : "FAILED", r.connected, r.clients, r.hz, r.connect_ms, r.server_cpu_us_mean, r.server_cpu_us_p50, r.server_cpu_us_p99, r.server_cpu_us_max,
                    r.tick_budget_us, r.server_send_kbps, r.send_kbps_per_client, r.server_send_packets, r.server_receive_kbps, r.receive_kbps_per_client, r.server_receive_packets,
                    static_cast<unsigned long long>(r.snapshots_received), static_cast<unsigned long long>(r.snapshots_sent), static_cast<unsigned long long>(r.inputs_received),
                    static_cast<unsigned long long>(r.inputs_sent), static_cast<unsigned long long>(r.events_received), static_cast<unsigned long long>(r.events_sent),
                    static_cast<unsigned long long>(r.dropped), static_cast<unsigned long long>(r.connect_dropped), static_cast<unsigned long long>(r.disconnects), r.error.empty() ? "" : ": ", r.error.c_str());
    }
    return r.ok ? 0 : 1;
}

int cmd_stats(const Args& args) {
    Address server;
    Key key{};
    const platform::WipeOnExit wipe_key(key.data(), key.size());
    std::uint32_t key_id = kDefaultTokenKeyId, timeout = 2;  // timeout: seconds to wait for the host's answer
    if (!parse_address(args.positional(), server)) return fail("net stats: <addr:port> required");
    if (std::string error; !token_key(args, "net stats", key, error)) return fail(error.empty() ? "net stats: --key env:<variable>|file:<path> is required" : error);
    if (!args.number("--key-id", key_id)) return fail("net stats: bad --key-id");
    if (!args.number("--timeout", timeout) || timeout == 0 || timeout > 3600) return fail("net stats: --timeout takes seconds, 1 to 3600");
    std::string json;
    if (!query_server_stats(server, key, static_cast<std::uint8_t>(key_id), json, static_cast<int>(timeout) * 1000)) return std::printf("no answer from %s\n", to_string(server).c_str()), 1;
    std::printf("%s\n", json.c_str());
    return 0;
}

int cmd_profiles() {
    for (std::string_view name : sim_profile_names()) {
        SimProfile p;
        (void)sim_profile(name, p);
        std::printf("%-10.*s latency %5.1f ms jitter %4.1f ms loss %5.2f %% burst %4.2f %% x %.0f duplicate %4.2f %% reorder %4.2f %% (%2.0f ms) bandwidth %6.0f kbps queue %u bytes\n",
                    static_cast<int>(name.size()), name.data(), p.latency_ms, p.jitter_ms, p.loss * 100, p.burst_loss * 100, p.burst_length, p.duplicate * 100, p.reorder * 100, p.reorder_ms,
                    p.bandwidth_kbps, p.queue_bytes);
    }
    return 0;
}

SessionCommand g_session_command = nullptr;

int net_command(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("net")).c_str(), stdout); return 2; }
    const Args a{args};
    const std::string_view sub = args[0];
    if (sub == "session") {
        if (g_session_command == nullptr) return std::printf("jage net session: this binary carries no replication\n"), 2;
        return g_session_command(args.subspan(1));
    }
    if (sub == "host") return cmd_host(a);
    if (sub == "connect") return cmd_connect(a);
    if (sub == "token") return cmd_token(a);
    if (sub == "simulate") return cmd_simulate(a);
    if (sub == "load") return cmd_load(a);
    if (sub == "stats") return cmd_stats(a);
    if (sub == "profiles") return cmd_profiles();
    std::fputs(core::usage_text(*core::find_command("net")).c_str(), stdout);
    return 2;
}

JAGE_COMMAND("net", "net", "the transport: run a host, connect a client, issue a connect token, simulate network profiles, measure a server under load, query a host's stats",
             "host [--bind <addr:port>] (--key env:<variable>|file:<path> [--key-id <n>] [--public <addr:port>]... | --lan <name> [--join-code <n>] [--discovery-port <p>]) [--websocket "
             "<port> [--websocket-bind <address>] [--web-proxy <address>]...] [--webtransport <port> [--cert <pem> --cert-key <pem>]] [--web-host <name>]... [--web-origin <origin>]... [--max-clients <n>] [--seconds <s>] [--no-echo] [--json] | connect (<addr:port> "
             "(--key env:<variable>|file:<path> [--key-id <n>] [--client-id <n>] | --token <file>) | --lan --join-code <n> [--discovery-port <p>] [--host <addr>]...) [--websocket <url> "
             "| --webtransport <addr:port> --cert-sha256 <hex>] [--messages <n>] [--size <bytes>] [--channel <c>] [--rate <per s>] [--profile <name>] [--seconds "
             "<s>] [--timeout <s>] [--json] | token --key env:<variable>|file:<path> --server <addr:port>... [--key-id <n>] [--client-id <n>] [--account <n>] [--character <n>] [--game-master] [--expire <s>] "
             "[--timeout <s>] --out <file> | simulate [--link loopback|steam] [--profile <name>|all] [--latency <ms>] [--jitter <ms>] [--loss <p>] [--duplicate <p>] [--reorder <p>] [--kbps <n>] [--clients <n>] "
             "[--seconds <s>] [--rate <per s>] [--size <bytes>] [--budget <kbps>] [--seed <n>] [--json] | load [--clients <n>] [--hz <n>] [--seconds <s>] [--snapshot-bytes <n>] "
             "[--input-bytes <n>] [--event-bytes <n>] [--event-every <ticks>] [--budget-kbps <n>] [--ipv6] [--json] | stats <addr:port> --key env:<variable>|file:<path> [--key-id <n>] [--timeout <s>] | profiles | "
             "session host [--bind <addr:port>] [--key env:<variable>|file:<path> [--key-id <n>]] [--public <addr:port>]... [--lan <name> [--join-code <n>] [--discovery-port <p>]] "
             "[--websocket <port> [--websocket-bind <address>] [--web-proxy <address>]...] [--webtransport <port> [--cert <pem> --cert-key <pem>]] [--web-host <name>]... [--web-origin <origin>]... "
             "[--hz <n>] [--npcs <n>] [--area <m>] [--radius <m>] [--max-clients <n>] [--stop-at <tick>] [--seconds <s>] [--port-file <file>] [--json] | session join <addr:port>|<web endpoint> "
             "(--key env:<variable>|file:<path> [--key-id <n>] [--client-id <n>] | --token <file> | --lan --join-code <n> [--discovery-port <p>]) [--hz <n>] [--profile <name>] [--thin] "
             "[--until-synchronised] [--stop-at <tick>] [--seconds <s>] [--timeout <s>] [--corrections] [--correction-log] [--json] | session play [--clients <n>] [--npcs <n>] [--hz <n>] [--profile <name>] "
             "[--seconds <s>] [--origin <x,y,z>] [--thin] [--corrections] [--correction-log] [--world-hash] [--out <dir>] [--view] [--capture <dir>] [--record <mp4>] [--view-csv <file>] [--view-size WxH] [--view-fps <n>] [--view-from <s>] [--view-seconds <s>] [--camera orbit|top|follow] [--camera-script <json>] [--focus <client>] [--no-overlay] [--json] | session bench [--clients <n>] [--npcs <n>] [--hz <n>] [--seconds <s>] [--repeats <n>] [--profile <name>] [--radius <m>] [--area <m>] "
             "[--snapshot-bytes <n>] [--budget-kbps <n>] [--seed <n>] [--world <index.jageworld>] [--origin <x,y,z>] [--interest-hash] [--wire-hash] [--workers <n>] [--predict] [--push-every <ticks>] [--authority off|on|cheat] [--scene sea|ground] [--out <dir>] [--world-hash] "
             "[--view] [--capture <dir>] [--record <mp4>] [--view-csv <file>] [--view-size WxH] [--view-fps <n>] [--view-from <s>] [--view-seconds <s>] [--camera orbit|top|follow] [--camera-script <json>] [--focus <client>] [--no-overlay] [--json]",
             &net_command, None,
             {.values = "bind key-id public lan join-code discovery-port websocket websocket-bind web-proxy webtransport web-host web-origin max-clients seconds client-id "
                          "host cert-sha256 messages size channel rate profile timeout server account character expire link latency jitter loss duplicate reorder kbps "
                          "clients budget seed hz snapshot-bytes input-bytes event-bytes event-every budget-kbps npcs area radius stop-at origin view-size view-fps view-from "
                          "view-seconds camera focus repeats workers push-every authority scene",
              .paths = "key cert cert-key token out port-file capture record view-csv camera-script world",
              .flags = "no-echo json game-master ipv6 thin until-synchronised corrections correction-log world-hash view no-overlay interest-hash wire-hash predict"});

// The loopback host with two clients behind the D21 profile: every channel keeps its contract.
bool probe_loopback() {
    SimulationRun run;
    (void)sim_profile("d21", run.profile);
    run.clients = 2;
    run.seconds = 2;
    run.rate = 30;
    return run_simulation(run).ok;
}
JAGE_TEST_SCENE_PROBE("net.loopback", "net", &probe_loopback);

}  // namespace

void set_session_command(SessionCommand fn) noexcept { g_session_command = fn; }

}  // namespace jage::net
