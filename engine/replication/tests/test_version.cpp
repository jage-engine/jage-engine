// The protocol version's code and build parts, the server's refusal with its reply and delayed close, the operator's override.
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "internal.hpp"
#include "raw_client.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/simulator.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;
constexpr std::string_view kCodeA = "1a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f708192a3b4c5d6e7f809";
constexpr std::string_view kCodeB = "90a1b2c3d4e5f6071a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f7080";
constexpr std::uint64_t kA = 0x1a2b3c4d5e6f7081ull;

// The process's running code as a test sets it: forgotten first, so the next value takes.
void use_code(std::string_view sources, std::string_view detail = "Game") {
    scripting::clear_running_code();
    if (!sources.empty()) (void)scripting::set_running_code(sources, detail);
}

struct Lines {
    std::vector<std::pair<core::Severity, std::string>> all;
    [[nodiscard]] std::size_t count(core::Severity s, std::string_view part) const {
        std::size_t n = 0;
        for (const auto& [severity, text] : all)
            if (severity == s && text.find(part) != std::string::npos) ++n;
        return n;
    }
    [[nodiscard]] std::string first(std::string_view part) const {
        for (const auto& [severity, text] : all)
            if (text.find(part) != std::string::npos) return text;
        return {};
    }
};
void keep_line(const core::Diagnostic& d, void* user) { static_cast<Lines*>(user)->all.emplace_back(d.severity, std::string(d.message)); }

// Captures the diagnostics while it lives; the previous sink comes back after it.
struct Capture {
    Lines lines;
    core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    Capture() {
        before = core::diagnostic_sink(&before_user);
        core::set_diagnostic_sink(&keep_line, &lines);
    }
    ~Capture() { core::set_diagnostic_sink(before, before_user); }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
};

LocalHostOptions sea_host(std::uint32_t clients, std::int64_t& now, std::string_view client_code = {}) {
    LocalHostOptions o;
    o.clients = clients;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [client_code](Session& s) {
        if (s.client() != nullptr && !client_code.empty()) use_code(client_code);
        SeaRules rules;
        rules.push_every = 0;
        install_sea(s, rules);
    };
    return o;
}

// Each side runs the same code it had when its world was set up.
void frame(LocalHost& host, std::int64_t& now, std::string_view client_code, std::string_view server_code) {
    now += kFrame;
    use_code(client_code);
    for (std::size_t i = 0; i < host.client_count(); ++i) host.client(i).update(now);
    use_code(server_code);
    host.server().update(now);
}

// The server steps while the clients' replication stands still: only what a test sends by hand reaches the server.
void run_server(LocalHost& host, std::int64_t& now, std::uint32_t frames) {
    for (std::uint32_t f = 0; f < frames; ++f) {
        now += kFrame;
        for (std::size_t i = 0; i < host.client_count(); ++i) host.client(i).transport_client()->update(now);
        host.server().update(now);
    }
}

void connect_all(LocalHost& host, std::int64_t& now) {
    for (std::size_t i = 0; i < host.client_count(); ++i) replication::testing::raw_connect(host, i, now);
    for (std::uint32_t f = 0; f < 240; ++f) {
        bool all = true;
        for (std::size_t i = 0; i < host.client_count(); ++i) all = all && host.client(i).transport_client()->state() == net::ClientState::Connected;
        if (all) return;
        run_server(host, now, 1);
    }
}

void send_version(Session& client, const NetProtocolVersion& v) {
    BitWriter w;
    detail::write_version(w, v);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    (void)client.transport_client()->send(kChannelReliable, bytes);
}

const NetConnection* connection_of(Session& s) {
    const ecs::Entity e = s.client()->connection();
    return s.world().alive(e) ? s.world().get_read<NetConnection>(e) : nullptr;
}

}  // namespace

// An older engine's 25-byte version (engine part 9) is read as another engine before its length: VersionMismatch, mask 1; the same
// 25 bytes with this engine's part are malformed: ProtocolError.
JAGE_TEST(authority, an_older_engines_25_byte_version_closes_with_version_mismatch) {
    use_code("");
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(2, now));
    connect_all(host, now);
    const NetProtocolVersion v = protocol_version(0);
    for (std::size_t i = 0; i < 2; ++i) {
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Version), 8);
        w.write(i == 0 ? 9u : v.engine, 32);
        w.write(v.game, 32);
        w.write(v.events, 64);
        w.write(v.components, 64);
        check(w.byte_size() == 25, "the old message is 25 bytes");
        std::vector<std::uint8_t> bytes;
        w.copy_to(bytes);
        (void)host.client(i).transport_client()->send(kChannelReliable, bytes);
    }
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
    check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "the older engine's message closes with VersionMismatch");
    check(host.client(1).transport_client()->state() == net::ClientState::Disconnected && host.client(1).transport_client()->last_reason() == net::DisconnectReason::ProtocolError,
          "the same length with this engine's part is malformed");
    check(log.lines.count(core::Severity::Warning, "runs another engine wire format (engine 9 against this server's " + std::to_string(v.engine) + "; the other parts unread)") == 1,
          "the server's line names the engine part alone");
}

// --accept-code exempts the code part only: a client of the accepted code whose events differ is refused, and the line names the events.
JAGE_TEST(authority, an_accepted_code_is_still_refused_when_another_part_differs) {
    use_code(kCodeB);
    Capture log;
    std::int64_t now = 0;
    LocalHostOptions o = sea_host(1, now);
    o.server.accept.push_back({VersionPart::Code, kA});
    LocalHost host(o);
    connect_all(host, now);
    NetProtocolVersion v = protocol_version(0);
    v.code = kA;
    v.events += 1;
    send_version(host.client(0), v);
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
    check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "the client of the accepted code with other events is refused");
    const std::string line = log.lines.first("disconnected (VersionMismatch)");
    check(line.find("runs other network events (") != std::string::npos && line.find("other game code") == std::string::npos, "the line names the events, not the accepted code");
    use_code("");
}

namespace {
// The game code of every close a test watches: each side's connection as its receive left it.
struct Closes {
    std::vector<std::pair<NetDisconnectReason, std::uint16_t>> seen;
    void take(Session& s) {
        const std::span<const NetConnectionEvent> events = s.server() != nullptr ? s.server()->connection_events() : s.client()->connection_events();
        for (const NetConnectionEvent& e : events) {
            if (e.state != NetLinkState::Disconnected || !s.world().alive(e.connection)) continue;
            const NetConnection* nc = s.world().get_read<NetConnection>(e.connection);
            if (nc != nullptr) seen.emplace_back(nc->reason, nc->game_code);
        }
    }
    [[nodiscard]] bool has(NetDisconnectReason r) const {
        for (const auto& [reason, code] : seen)
            if (reason == r) return true;
        return false;
    }
    [[nodiscard]] bool all_zero() const {
        for (const auto& [reason, code] : seen)
            if (code != 0) return false;
        return !seen.empty();
    }
};
}  // namespace

// Replication's own closes carry game code 0 on both sides: a version refusal's details travel in the server's version, never in it.
JAGE_TEST(events, game_code_stays_zero_for_every_engine_close) {
    Closes closes;
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(1, now, kCodeA));
        for (std::uint32_t f = 0; f < 300 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) {
            frame(host, now, kCodeA, kCodeB);
            closes.take(host.client(0));
            closes.take(host.server());
        }
    }
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(1, now));
        connect_all(host, now);
        BitWriter cut;
        cut.write(static_cast<std::uint8_t>(detail::Msg::Version), 8);
        cut.write(protocol_version(0).engine, 32);
        std::vector<std::uint8_t> bytes;
        cut.copy_to(bytes);
        (void)host.client(0).transport_client()->send(kChannelReliable, bytes);
        for (std::uint32_t f = 0; f < 60; ++f) {
            run_server(host, now, 1);
            closes.take(host.server());
        }
    }
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(1, now));
        for (std::uint32_t f = 0; f < 120; ++f) {
            now += kFrame;
            host.update(now);
        }
        // the client goes silent: the server's transport times it out
        for (std::uint32_t f = 0; f < 60 * 15; ++f) {
            now += kFrame;
            host.server().update(now);
            closes.take(host.server());
        }
    }
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(1, now));
        for (std::uint32_t f = 0; f < 120; ++f) {
            now += kFrame;
            host.update(now);
        }
        host.server().transport_server()->shutdown();
        for (std::uint32_t f = 0; f < 60; ++f) {
            now += kFrame;
            host.client(0).update(now);
            closes.take(host.client(0));
        }
    }
    use_code("");
    check(closes.has(NetDisconnectReason::VersionMismatch) && closes.has(NetDisconnectReason::ProtocolError) && closes.has(NetDisconnectReason::Timeout) &&
              closes.has(NetDisconnectReason::ServerShutdown),
          "the four closes happened");
    check(closes.all_zero(), "each carries game code 0");
}

// The client stores the server's reply and compares it part by part: its line, the player's text and the server's line name both codes.
JAGE_TEST(authority, a_refused_client_learns_the_servers_version_and_both_hashes) {
    Capture log;
    std::int64_t now = 0;
    use_code(kCodeB);
    LocalHost host(sea_host(1, now, kCodeA));
    std::int64_t refused_at = -1;
    for (std::uint32_t f = 0; f < 600 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) {
        frame(host, now, kCodeA, kCodeB);
        if (refused_at < 0 && host.server().server()->stats().versions_refused == 1) refused_at = now;
    }
    use_code("");
    const NetConnection* nc = connection_of(host.client(0));
    check(nc != nullptr && nc->reason == NetDisconnectReason::VersionMismatch && nc->game_code == 0, "the client reads VersionMismatch and game code 0");
    check(refused_at >= 0 && now - refused_at < 2'500'000'000, "the client closed on the reply, before the server's 2.5 s");
    check(host.server().server()->stats().version_replies == 1, "the server replied with its own version");
    check(host.client(0).client()->version_refusal_text() ==
              "Incompatible version. Check that you and the server are using the same game build. The server runs another version of the game (yours 1a2b3c4d5e6f7081, the server's 90a1b2c3d4e5f607).",
          "the player's text names both codes");
    check(log.lines.count(core::Severity::Warning, "the server closed the connection: version-mismatch, it runs other game code (this client's 1a2b3c4d5e6f7081, the server's 90a1b2c3d4e5f607)") == 1,
          "the client's line names both");
    check(log.lines.count(core::Severity::Warning, "connection 1 runs other game code (code 1a2b3c4d5e6f7081 against this server's 90a1b2c3d4e5f607; engine, game, events, components and build equal): disconnected (VersionMismatch)") == 1,
          "the server's line names both");
}

// The Debug and the Release build of one game are two codes. The side that knows it says it in words beside the hashes; neither what is refused nor
// what is sent changes.
JAGE_TEST(authority, a_debug_and_a_release_build_that_meet_are_named_in_words) {
    const jage::test::TempDir dir("replication-debug-code");
    const auto built = [&](std::string_view folder, std::string_view sources, bool debug) {
        const std::string file = dir.path() + "/cache/code/csharp/" + std::string(folder) + "/Game/" + (debug ? "Debug" : "Release") + "/net10.0/Game.dll";
        check(platform::create_directories(std::string(platform::parent_path(file))) &&
                  platform::write_text(file + ".inputs", "inputs untrusted\nsources " + std::string(sources) + "\n" + (debug ? "code debug\n" : "")), "the hashes beside an assembly are written");
        return file;
    };
    const auto runs = [](const std::string& file) {
        scripting::clear_running_code();
        (void)scripting::set_running_code(scripting::assembly_sources(file), "Game", file);
    };
    const std::string release = built("out", kCodeA, false), debug = built("out-debug", kCodeB, true);
    const std::string both = ": start both as Debug or both as Release (--code, in the editor Play > Debug Code)";
    struct Meeting { const std::string &client, &server; std::string text, client_line, server_line; };
    const Meeting meetings[] = {
        {debug, release, " This game runs Debug code and the server the Release code of the same game" + both + ".", "; this client runs Debug code and the server the Release code of the same game" + both,
         "; this server runs Release code and the client the Debug code of the same game" + both},
        {release, debug, " This game runs Release code and the server the Debug code of the same game" + both + ".", "; this client runs Release code and the server the Debug code of the same game" + both,
         "; this server runs Debug code and the client the Release code of the same game" + both},
    };
    for (const Meeting& m : meetings) {
        Capture log;
        std::int64_t now = 0;
        runs(m.server);
        LocalHostOptions o = sea_host(1, now);
        const auto plain = o.setup;
        o.setup = [&](Session& s) {
            if (s.client() != nullptr) runs(m.client);
            plain(s);
        };
        LocalHost host(o);
        for (std::uint32_t f = 0; f < 600 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) {
            now += kFrame;
            runs(m.client);
            host.client(0).update(now);
            runs(m.server);
            host.server().update(now);
        }
        check(connection_of(host.client(0))->reason == NetDisconnectReason::VersionMismatch && host.server().server()->stats().versions_refused == 1, "the server refuses the other build");
        check(host.client(0).client()->version_refusal_text().ends_with(")." + m.text), "the player's text says which is Debug and which Release");
        check(log.lines.first("the server closed the connection: version-mismatch").ends_with(m.client_line), "the client's line says it");
        check(log.lines.first("connection 1 runs other game code").ends_with("): disconnected (VersionMismatch)" + m.server_line), "the server's line says it");
    }
    // without the other build beside it a Debug side still knows its own kind, and a Release side says nothing it does not know
    const NetProtocolVersion ours = protocol_version(0);
    NetProtocolVersion here = ours, there = ours;
    here.code = kA;
    there.code = 0x1122334455667788ull;
    scripting::RunningCode own;
    own.value = here.code;
    own.kind = scripting::CodeKind::Hash;
    check(detail::client_refusal_text(here, &there, own) == version_refusal_text(here, &there), "a Release client that knows no Debug build adds nothing");
    own.debug = true;
    // the other side may as well run Debug code of other sources, so the words claim nothing about it
    const std::string way = " runs Release code, start both the same way (--code, in the editor Play > Debug Code), else both from the same scripts";
    check(detail::client_refusal_text(here, &there, own) == version_refusal_text(here, &there) + " This game runs Debug code: when the server" + way + ".", "a Debug client names its own kind");
    check(detail::refusal_line(1, kVersionCode, there, here, false, own).ends_with("; this server runs Debug code: when the client" + way), "and so does a Debug server");
    check(detail::client_refusal_text(here, nullptr, own) == version_refusal_text(here, nullptr), "without the server's version nothing is known of its code");
    there.code = 0;
    check(!detail::client_refusal_line(here, &there, own).contains("Debug"), "a server without a known code is no Release build");
    use_code("");
}

// Another engine build is refused while the server's own is known, and both lines and the player's text name the two builds; built
// outside a checkout (its build unknown) the server compares no build part and says so.
JAGE_TEST(authority, another_engine_build_is_refused_and_named) {
    use_code("");
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    connect_all(host, now);
    const NetProtocolVersion ours = protocol_version(0);
    NetProtocolVersion v = ours;
    v.build = 0x2bd8b9045abcull;
    send_version(host.client(0), v);
    if (ours.build == 0) {
        run_server(host, now, 180);
        check(host.client(0).transport_client()->state() == net::ClientState::Connected, "a server whose build is unknown admits another build");
        check(log.lines.count(core::Severity::Info, "this server's engine build is unknown") == 1, "and says it compares none");
        return;
    }
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
    check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "another build is refused");
    check(log.lines.count(core::Severity::Warning, "connection 1 runs another engine build (build 2bd8b9045abc against this server's " + build_text(ours.build) + "; engine, game, events, components and code equal)") == 1,
          "the server's line names both builds");
    check(version_refusal_text(v, &ours) == "Incompatible version. Check that you and the server are using the same game build. The server runs another engine build (yours 2bd8b9045abc, the server's " + build_text(ours.build) + ").",
          "the player's text names both builds");
}

// 20 refusals of one mask in 1 s give one line; the next one after 10 s says 19 more; another mask is logged at once.
JAGE_TEST(authority, mismatch_lines_are_rate_limited_per_mask) {
    use_code("");
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(21, now));
    connect_all(host, now);
    NetProtocolVersion game = protocol_version(0), events = protocol_version(0);
    game.game += 1;
    events.events += 1;
    for (std::size_t i = 0; i < 20; ++i) {
        send_version(host.client(i), game);
        run_server(host, now, 2);
    }
    send_version(host.client(20), events);
    run_server(host, now, 2);
    check(log.lines.count(core::Severity::Warning, "runs another game version") == 1, "20 refusals of one mask in 1 s give one line");
    check(log.lines.count(core::Severity::Warning, "runs other network events") == 1, "another mask is logged at once");
    run_server(host, now, 60 * 10);
    Session& late = host.add_client();
    replication::testing::raw_connect(host, host.client_count() - 1, now);
    for (std::uint32_t f = 0; f < 240 && late.transport_client()->state() != net::ClientState::Connected; ++f) run_server(host, now, 1);
    send_version(late, game);
    run_server(host, now, 4);
    check(log.lines.count(core::Severity::Warning, "runs another game version") == 2 && log.lines.count(core::Severity::Warning, "(19 more of this kind since the last line)") == 1,
          "the line after 10 s counts the 19 it held back");
}

// --accept-code B lets a client of code B through beside the server's own, with the start Warning and the Info line per connection.
JAGE_TEST(authority, an_accepted_code_is_admitted_and_named) {
    Capture log;
    std::int64_t now = 0;
    use_code(kCodeB);
    LocalHostOptions o = sea_host(1, now, kCodeA);
    o.server.accept.push_back({VersionPart::Code, kA});
    LocalHost host(o);
    for (std::uint32_t f = 0; f < 180; ++f) frame(host, now, kCodeA, kCodeB);
    use_code("");
    check(host.server().server()->stats().in_game == 1 && host.client(0).client()->stats().spawns > 0, "the accepted code goes in game");
    check(log.lines.count(core::Severity::Warning, "this server admits clients of code 1a2b3c4d5e6f7081 beside its own 90a1b2c3d4e5f607 (--accept-code)") == 1, "the start Warning");
    check(log.lines.count(core::Severity::Info, "connection 1 runs code 1a2b3c4d5e6f7081, admitted by --accept-code") == 1, "the Info line of the connection");
}

// A client whose build is unknown (0) is refused by a server whose build is known, and admitted with --accept-build 000000000000.
JAGE_TEST(authority, a_client_with_build_0_is_refused_by_a_known_build) {
    use_code("");
    Capture log;
    NetProtocolVersion v = protocol_version(0);
    // built outside a checkout the server's own build is 0 too: it compares none and admits the client either way
    const bool known = v.build != 0;
    v.build = 0;
    for (const bool accepted : {false, true}) {
        std::int64_t now = 0;
        LocalHostOptions o = sea_host(1, now);
        if (accepted) o.server.accept.push_back({VersionPart::Build, 0});
        LocalHost host(o);
        connect_all(host, now);
        send_version(host.client(0), v);
        BitWriter in_game;
        in_game.write(static_cast<std::uint8_t>(detail::Msg::InGame), 8);
        std::vector<std::uint8_t> bytes;
        in_game.copy_to(bytes);
        (void)host.client(0).transport_client()->send(kChannelReliable, bytes);
        for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
        if (accepted || !known) check(host.client(0).transport_client()->state() == net::ClientState::Connected && host.server().server()->stats().in_game == 1, "accept holding build 0 admits it");
        else check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "build 0 is refused by a known build");
    }
    check(log.lines.count(core::Severity::Warning, "runs another engine build (build 000000000000 against this server's") == (known ? 1u : 0u), "the refusal names the unknown build");
}

// --accept-build B admits a client of build B with the start Warning and the Info line, and still refuses one whose code differs.
JAGE_TEST(authority, an_accepted_build_is_admitted_and_named) {
    Capture log;
    use_code(kCodeB);
    const NetProtocolVersion ours = protocol_version(0);
    // built outside a checkout the server compares no build part: the accepted build stays all the same, with no Info line
    const bool known = ours.build != 0;
    std::int64_t now = 0;
    LocalHostOptions o = sea_host(2, now);
    o.server.accept.push_back({VersionPart::Build, 0x2bd8b9045abcull});
    LocalHost host(o);
    connect_all(host, now);
    NetProtocolVersion same = ours, other = ours;
    same.build = other.build = 0x2bd8b9045abcull;
    other.code = kA;
    send_version(host.client(0), same);
    send_version(host.client(1), other);
    for (std::uint32_t f = 0; f < 240 && host.client(1).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
    use_code("");
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "the accepted build stays");
    check(host.client(1).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "the accepted build with other code is refused");
    check(log.lines.count(core::Severity::Warning, "this server admits clients of engine build 2bd8b9045abc beside its own " + build_text(ours.build) + " (--accept-build)") == 1, "the start Warning");
    check(log.lines.count(core::Severity::Info, "connection 1 runs engine build 2bd8b9045abc, admitted by --accept-build") == (known ? 1u : 0u), "the Info line of the connection");
}

// A command message is read ahead of its apply only once its connection's version is accepted.
JAGE_TEST(authority, commands_before_an_accepted_version_are_not_read_ahead) {
    use_code("");
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    connect_all(host, now);
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Commands), 8);
    w.varint(0);
    w.write(0, 32);
    w.varint(0);
    w.varint(0);
    w.varint(0);
    w.varint(0);
    std::vector<std::uint8_t> commands;
    w.copy_to(commands);
    const ServerStats& stats = host.server().server()->stats();
    (void)host.client(0).transport_client()->send(kChannelSnapshot, commands);
    run_server(host, now, 4);
    check(stats.commands_read_ahead == 0 && stats.commands == 0, "a command message before the version is neither read ahead nor applied");
    send_version(host.client(0), protocol_version(0));
    run_server(host, now, 4);
    (void)host.client(0).transport_client()->send(kChannelSnapshot, commands);
    run_server(host, now, 4);
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "the version is accepted");
    check(stats.commands_read_ahead == 1 && stats.commands == 1, "after the accepted version the message is read ahead and applied");
}

// The server's reply is lost: the client reads VersionMismatch from the delayed close and the text without details.
JAGE_TEST(authority, a_lost_reply_gives_the_text_without_details) {
    Capture log;
    std::int64_t now = 0;
    use_code(kCodeB);
    LocalHost host(sea_host(1, now, kCodeA));
    const net::SimProfile clear;
    net::SimProfile lossy;
    lossy.loss = 1;
    bool lost = false, restored = false;
    for (std::uint32_t f = 0; f < 600 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) {
        frame(host, now, kCodeA, kCodeB);
        if (!lost && host.server().server()->stats().versions_refused == 1) lost = host.set_profile(0, clear, lossy);
        if (lost && !restored && host.server().transport_server()->client_count() == 0) restored = host.set_profile(0, clear, clear);
    }
    use_code("");
    const NetConnection* nc = connection_of(host.client(0));
    check(lost && restored, "the reply went into a lossy link that cleared at the close");
    check(nc != nullptr && nc->reason == NetDisconnectReason::VersionMismatch, "the client reads VersionMismatch from the close");
    check(host.client(0).client()->version_refusal_text() == "Incompatible version. Check that you and the server are using the same game build.",
          "the text without details");
    check(log.lines.count(core::Severity::Warning, "the server closed the connection: version-mismatch (its version did not arrive") == 1, "the client's line says the details are missing");
}

// A server of fewer than 8 slots still replies to a refused client: at least one may wait in the delayed close.
JAGE_TEST(authority, a_server_of_four_slots_still_replies_to_a_refused_client) {
    use_code("");
    std::int64_t now = 0;
    LocalHostOptions o = sea_host(2, now);
    o.max_clients = 4;
    LocalHost host(o);
    check(host.server().transport_server()->max_clients() == 4, "the server has 4 slots");
    connect_all(host, now);
    NetProtocolVersion v = protocol_version(0);
    v.game += 1;
    for (std::size_t i = 0; i < 2; ++i) send_version(host.client(i), v);
    run_server(host, now, 30);
    check(host.server().server()->stats().versions_refused == 2 && host.server().server()->stats().version_replies == 1, "the first refusal gets the reply, the second is closed at once");
}

JAGE_TEST(authority, a_newer_engine_needs_only_its_revision_to_explain_the_refusal) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (std::uint32_t f = 0; f < 120; ++f) frame(host, now, "", "");
    net::Server* server = host.server().transport_server();
    check(server != nullptr && server->connected(0) && connection_of(host.client(0))->state == NetLinkState::Connected, "the client is connected");
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Version), 8);
    const NetProtocolVersion v = protocol_version(0);
    w.write(v.engine + 1, 32);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    (void)server->send(0, kChannelReliable, bytes);
    for (std::uint32_t f = 0; f < 240 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) frame(host, now, "", "");
    const NetConnection* nc = connection_of(host.client(0));
    check(nc != nullptr && nc->reason == NetDisconnectReason::VersionMismatch, "the client closes with VersionMismatch");
    check(host.client(0).client()->version_status() == NetVersionStatus::UpdateRequired, "the newer wire revision requires a client update");
}

// A server's version toward the client that is cut short still closes it with VersionMismatch: the player reads the text without
// details, and the client's line says the server's version was malformed.
JAGE_TEST(authority, a_malformed_server_version_gives_the_text_without_details) {
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (std::uint32_t f = 0; f < 120; ++f) frame(host, now, "", "");
    net::Server* server = host.server().transport_server();
    check(server != nullptr && server->connected(0) && connection_of(host.client(0))->state == NetLinkState::Connected, "the client is connected");
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Version), 8);
    const NetProtocolVersion v = protocol_version(0);
    w.write(v.engine, 32);
    w.write(v.game, 32);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    (void)server->send(0, kChannelReliable, bytes);
    for (std::uint32_t f = 0; f < 240 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) frame(host, now, "", "");
    const NetConnection* nc = connection_of(host.client(0));
    check(nc != nullptr && nc->reason == NetDisconnectReason::VersionMismatch, "the client closes with VersionMismatch");
    check(host.client(0).client()->version_refusal_text() == "Incompatible version. Check that you and the server are using the same game build.",
          "the text without details");
    check(log.lines.count(core::Severity::Warning, "the server's version in its refusal is malformed") == 1, "the client says the server's version was malformed");
}

// A game that closes its own client with VersionMismatch is not refused by a server: an Info line says so, and the player gets the text
// without details, never "the server closed the connection".
JAGE_TEST(authority, a_games_own_version_mismatch_close_is_not_a_server_refusal) {
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (std::uint32_t f = 0; f < 120; ++f) frame(host, now, "", "");
    Session& client = host.client(0);
    const ecs::Entity conn = client.client()->connection();
    check(client.world().alive(conn), "the client has its connection");
    client.world().add(conn, ecs::type_id<NetDisconnectRequest>());
    client.world().get<NetDisconnectRequest>(conn)->reason = NetDisconnectReason::VersionMismatch;
    for (std::uint32_t f = 0; f < 240 && connection_of(client)->state != NetLinkState::Disconnected; ++f) frame(host, now, "", "");
    check(connection_of(client)->reason == NetDisconnectReason::VersionMismatch, "the client closed with VersionMismatch");
    check(client.client()->version_refusal_text() == "Incompatible version. Check that you and the server are using the same game build.", "the mismatch text");
    check(log.lines.count(core::Severity::Warning, "the server closed the connection") == 0, "no line says the server closed it");
    check(log.lines.count(core::Severity::Info, "this client closed the connection: version-mismatch, by the game's own decision") == 1, "the Info line names the game's decision");
}

// At most an eighth of the slots wait in the delayed close: on the test host's 16 a third refusal within 2.5 s is closed at once without the reply.
JAGE_TEST(authority, refusals_beyond_an_eighth_of_the_slots_close_at_once) {
    use_code("");
    std::int64_t now = 0;
    LocalHost host(sea_host(3, now));
    check(host.server().transport_server()->max_clients() == 16, "the test host has 16 slots");
    connect_all(host, now);
    NetProtocolVersion v = protocol_version(0);
    v.game += 1;
    for (std::size_t i = 0; i < 3; ++i) send_version(host.client(i), v);
    run_server(host, now, 30);
    check(host.server().server()->stats().versions_refused == 3 && host.server().server()->stats().version_replies == 2, "two replies, the third refusal without one");
    check(host.client(2).transport_client()->state() == net::ClientState::Disconnected && host.client(2).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch,
          "the third is closed at once");
    check(host.client(0).transport_client()->state() == net::ClientState::Connected && host.client(1).transport_client()->state() == net::ClientState::Connected, "the first two wait");
    run_server(host, now, 60 * 3);
    check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch && host.client(1).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch,
          "and are closed after 2.5 s");
}

JAGE_TEST(authority, the_server_compares_game_code_loaded_after_its_start) {
    use_code("");
    Capture log;
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now, kCodeA));
    check(log.lines.count(core::Severity::Info, "the server compares clients' code when its game code is known at the handshake") == 1, "the start line names the handshake rule");
    check(log.lines.first("clients' code is not compared").empty(), "a world created before the game loads promises no exemption");
    for (std::uint32_t f = 0; f < 300 && connection_of(host.client(0))->state != NetLinkState::Disconnected; ++f) frame(host, now, kCodeA, kCodeB);
    check(connection_of(host.client(0))->reason == NetDisconnectReason::VersionMismatch, "the code loaded before the handshake refuses another game");
    use_code("");
}

// A server with code 0 admits any code. A known server refuses code 0 without an explicit override.
JAGE_TEST(authority, the_three_kinds_of_code) {
    struct Case { std::string_view server, detail, line; core::Severity severity; };
    const Case admitting[] = {
        {"untrusted", "a path named through $(SolutionDir)", "this server's game code has no sources hash (a path named through $(SolutionDir)): clients' code is not compared", core::Severity::Warning},
        {"unknown", "Game", "the game assembly Game carries no sources hash (built outside jage script build): clients' code is not compared", core::Severity::Warning},
        {"", "", "the server compares clients' code when its game code is known at the handshake", core::Severity::Info},
    };
    for (const Case& c : admitting) {
        Capture log;
        std::int64_t now = 0;
        use_code(c.server, c.detail);
        LocalHost host(sea_host(1, now, kCodeA));
        for (std::uint32_t f = 0; f < 180; ++f) frame(host, now, kCodeA, c.server);
        check(log.lines.count(c.severity, c.line) == 1, "the server's start line of its kind");
        check(host.server().server()->stats().in_game == 1, "and it admits a client's code");
    }
    for (const bool accepted : {false, true}) {
        Capture log;
        std::int64_t now = 0;
        use_code(kCodeB);
        LocalHostOptions o = sea_host(1, now, "unknown");
        if (accepted) o.server.accept.push_back({VersionPart::Code, 0});
        LocalHost host(o);
        for (std::uint32_t f = 0; f < 300 && connection_of(host.client(0))->state != NetLinkState::Disconnected && host.server().server()->stats().in_game == 0; ++f) frame(host, now, "unknown", kCodeB);
        if (accepted) {
            check(host.server().server()->stats().in_game == 1, "--accept-code 0000000000000000 admits a client with code 0");
        } else {
            check(connection_of(host.client(0))->reason == NetDisconnectReason::VersionMismatch, "a client with code 0 is refused by a known code");
            check(log.lines.count(core::Severity::Warning, "this client's game code is unknown") == 1, "and its line names its kind");
        }
    }
    use_code("");
}

JAGE_TEST(authority, the_login_ticket_explains_a_protocol_mismatch_before_connecting) {
    SessionOptions options;
    options.role = NetRole::Client;
    Session client(options);
    const auto to = net::Address::ipv4(127, 0, 0, 1, 7700);
    const auto ticket = [&](std::uint64_t id) { return local_token(1, std::span(&to, 1), id); };
    std::string error;
    check(!client.connect_udp(ticket(options.protocol_id + 1), error) && error.starts_with("Update required."), "newer server asks for a client update");
    check(client.client()->version_refusal_text() == error && client.client()->version_status() == NetVersionStatus::UpdateRequired, "the game sees the early refusal");
    check(!client.connect_udp(ticket(options.protocol_id - 1), error) && error.starts_with("Server outdated."), "older server needs the update");
    check(!client.connect_udp(ticket(123), error) && error.starts_with("Incompatible version."), "custom IDs have no ordering");
    check(!client.connect_udp({}, error) && error == "not a connect token" && client.client()->version_refusal_text().empty(), "a malformed ticket clears the advice");
    check(client.transport_client()->state() == net::ClientState::Disconnected, "no transport handshake started");
    check(client.client()->version_status() == NetVersionStatus::None, "no stale status on malformed input");
    check(!client.connect_udp(ticket(options.protocol_id + 1), error), "a second refusal");
    const bool dialled = client.connect_udp(ticket(options.protocol_id), error);
    check(client.client()->version_status() == NetVersionStatus::None && client.client()->version_refusal_text().empty(), "a matching retry clears the notice");
#if defined(__EMSCRIPTEN__)
    check(!dialled && error == "a page has no UDP: join over a wss:// or https:// endpoint of the server", "a wasm module has no UDP socket and says what to use");
#else
    check(dialled, "a matching retry connects");
#endif
}

JAGE_TEST(authority, login_advice_uses_version_numbers_and_never_orders_hashes) {
    auto ours = protocol_version(3);
    auto theirs = ours;
    theirs.game = 4;
    check(version_refusal_text(ours, &theirs).starts_with("Update required."), "older game client");
    check(version_refusal_text(theirs, &ours).starts_with("Server outdated."), "older game server");
    theirs = ours;
    ++theirs.engine;
    check(version_refusal_text(ours, &theirs).starts_with("Update required."), "older engine client");
    check(version_refusal_text(theirs, &ours).starts_with("Server outdated."), "older engine server");
    theirs = ours;
    ours.build = 1;
    theirs.build = 2;
    check(version_refusal_text(ours, &theirs).starts_with("Incompatible version."), "a commit hash is not an update number");
    check(version_refusal_text(ours, nullptr).starts_with("Incompatible version."), "without a reply the direction is unknown");
}

JAGE_TEST(authority, a_refused_switch_preserves_the_live_connection_and_reports_the_target_version) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (int i = 0; i < 100; ++i) frame(host, now, "", "");
    Session& s = host.client(0);
    const auto to = net::Address::ipv4(127, 0, 0, 1, 7700);
    const auto old = local_token(1, std::span(&to, 1), s.options().protocol_id - 1);
    std::string error;
    check(!s.switch_server(old, error) && s.client()->version_status() == NetVersionStatus::ServerOutdated, "the new server is older");
    check(s.transport_client()->state() == net::ClientState::Connected && connection_of(s)->state == NetLinkState::Connected, "the live server remains connected");
}

#if !defined(__EMSCRIPTEN__)
namespace {
struct SetupJoin {
    Session* client = nullptr;
    net::Address server;
    bool joined = false, waits = false;
};
SetupJoin* g_setup_join = nullptr;

std::int32_t join_in_setup(const JageApi*, JageSim*, std::uint32_t) {
    SetupJoin& j = *g_setup_join;
    std::string error;
    j.joined = j.client->connect_udp(local_token(1, std::span(&j.server, 1)), error);
    j.waits = !j.client->keeps_alive();
    use_code(kCodeA);
    return 1;
}
}  // namespace

// Bug: a client that joined in its game's setup sent the version of that moment, without the game's code, and was refused.
JAGE_TEST(authority, a_client_that_joins_in_its_setup_sends_the_version_known_after_it) {
    use_code("");
    Session server{SessionOptions{}};
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "the server listens");
    SessionOptions options;
    options.role = NetRole::Client;
    Session client(options);
    SetupJoin join{&client, server.listen_address()};
    g_setup_join = &join;
    {
        ecs::World world;
        sim::Simulation simulation(world, 60);
        scripting::ScriptHost host(world, simulation);
        check(host.load_static("setup-join", &join_in_setup, nullptr, error) && join.joined, "the game joins in its setup");
    }
    g_setup_join = nullptr;
    check(join.waits && client.keeps_alive(), "the handshake starts when the setup is over, on the keep-alive thread");
    // the client's owner stands from here on: its first frame loads
    const auto admitted = [&] {
        const auto connections = server.server()->connections();
        return connections.size() == 1 && server.server()->version_matched(connections.front());
    };
    const std::int64_t deadline = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (!admitted() && server.server()->stats().versions_refused == 0 && platform::monotonic_ns() < deadline) {
        server.update();
        platform::sleep_ns(1'000'000);
    }
    check(server.server()->stats().versions_refused == 0 && admitted(), "the server admits it with the code of the finished setup");
    check(client.transport_client()->connection_stats().messages_sent == 1, "one version");
    use_code("");
}
#endif
