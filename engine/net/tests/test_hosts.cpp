#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "net_fixture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "packet.hpp"
#include "jage/core/probes.hpp"
#include "jage/net/host.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/test.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

namespace {

std::string hex(const Key& k) {
    std::string s;
    char b[3];
    for (std::uint8_t v : k) {
        std::snprintf(b, sizeof b, "%02x", v);
        s += b;
    }
    return s;
}

// A UDP server on 127.0.0.1 echoing every message, updated on its own thread.
struct EchoServer {
    UdpLink link;
    std::unique_ptr<Server> server;
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> connects{0};
    std::unique_ptr<jage::test::Thread> thread;
    explicit EchoServer(const Key& key, Address bind = Address::ipv4(127, 0, 0, 1, 0)) {
        check(link.open(bind), "the server binds");
        ServerConfig sc;
        sc.token_keys = {{kDefaultTokenKeyId, key}};
        sc.public_addresses = {link.local_address()};
        server = std::make_unique<Server>(std::move(sc));
        server->add_link(link);
        thread = std::make_unique<jage::test::Thread>([this] {
            while (!stop.load()) {
                server->update(platform::monotonic_ns());
                Event e;
                while (server->poll(e)) {
                    if (e.kind == Event::Kind::Connected) ++connects;
                    if (e.kind == Event::Kind::Message) (void)server->send(e.client, e.channel, e.data);
                }
                platform::sleep_ns(200'000);
            }
        });
    }
    ~EchoServer() {
        stop = true;
        thread->join();
    }
};

std::array<std::uint8_t, kConnectTokenBytes> udp_token(const Key& key, const Address& server, std::uint64_t id) {
    std::array<std::uint8_t, kConnectTokenBytes> t{};
    TokenRequest r;
    r.client_id = id;
    r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    r.expire_seconds = r.timeout_seconds = jage::test::kNetworkBudgetSeconds;  // the token outlasts a stalled loopback
    r.servers = std::span<const Address>(&server, 1);
    r.key_id = kDefaultTokenKeyId;
    check(issue_connect_token(key, r, t), "token");
    return t;
}

// Echo round trips over real time; returns the number of echoes.
std::uint32_t echo_round_trips(Client& c, std::uint32_t count, std::uint8_t channel, std::vector<double>* rtts = nullptr) {
    std::uint32_t sent = 0, got = 0;
    const std::int64_t deadline = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (got < count && platform::monotonic_ns() < deadline) {
        const std::int64_t t = platform::monotonic_ns();
        if (sent < count && sent == got) {
            Bytes m = numbered(sent, 64);
            std::memcpy(m.data() + 8, &t, 8);
            if (c.send(channel, m) == SendResult::Queued) ++sent;
        }
        c.update(t);
        Event e;
        while (c.poll(e))
            if (e.kind == Event::Kind::Message && e.data.size() >= 16) {
                std::int64_t when = 0;
                std::memcpy(&when, e.data.data() + 8, 8);
                if (rtts != nullptr) rtts->push_back(static_cast<double>(platform::monotonic_ns() - when) / 1e3);
                ++got;
            }
    }
    return got;
}

bool connect_udp(Client& c, const std::array<std::uint8_t, kConnectTokenBytes>& token) {
    if (!c.connect(token, platform::monotonic_ns())) return false;
    const std::int64_t deadline = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (c.state() != ClientState::Connected && c.state() != ClientState::Disconnected && platform::monotonic_ns() < deadline) {
        c.update(platform::monotonic_ns());
        platform::sleep_ns(200'000);
    }
    return c.state() == ClientState::Connected;
}

}  // namespace

// The dedicated host shape on real UDP sockets, IPv4 and IPv6, with the operator's stats query.
JAGE_TEST(udp, sockets) {
    const Key key = test_key(3);
    EchoServer host(key);
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "the client binds");
    Client c(link);
    check(connect_udp(c, udp_token(key, host.link.local_address(), 1)), "connects over UDP");
    for (std::uint8_t channel = 0; channel < 3; ++channel) check(echo_round_trips(c, 200, channel) == 200, "every channel echoes over UDP");
    std::string json;
    check(query_server_stats(host.link.local_address(), key, kDefaultTokenKeyId, json, jage::test::kNetworkBudgetMs) && json.find("\"clients\":1") != std::string::npos &&
          json.find("\"relay\":false") != std::string::npos, "the stats query identifies the direct link");
    check(!query_server_stats(host.link.local_address(), test_key(4), kDefaultTokenKeyId, json, 300), "a query signed with another key gets no answer");
    c.disconnect();
    for (const std::int64_t give_up = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; c.state() != ClientState::Disconnected && platform::monotonic_ns() < give_up;) {
        c.update(platform::monotonic_ns());
        platform::sleep_ns(1'000'000);
    }
    check(c.state() == ClientState::Disconnected, "disconnects");

    Address v6;
    v6.kind = Address::Kind::IPv6;
    v6.bytes[15] = 1;
    UdpLink probe6;
    if (!probe6.open(v6)) {
        std::printf("udp: no IPv6 loopback on this host\n");
        return;
    }
    EchoServer host6(key, v6);
    UdpLink link6;
    check(link6.open(v6), "binds ::1");
    Client c6(link6);
    check(connect_udp(c6, udp_token(key, host6.link.local_address(), 2)), "connects over IPv6");
    check(echo_round_trips(c6, 50, 0) == 50, "echoes over IPv6");
}

// Classroom play-together: discovery beacons, the join code exchange, and a client connecting with the issued token.
JAGE_TEST(lan, discover_and_join) {
    LanHost host;
    LanHostConfig lc;
    lc.name = "Classroom";
    lc.bind = Address::ipv4(127, 0, 0, 1, 0);
    lc.discovery_port = 0;
    lc.join_code = 424242;
    check(host.start(lc), "the LAN host starts");
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> connected{0};
    jage::test::Thread t([&] {
        while (!stop.load()) {
            host.update(platform::monotonic_ns());
            Event e;
            while (host.server().poll(e)) {
                if (e.kind == Event::Kind::Connected) ++connected;
                if (e.kind == Event::Kind::Message) (void)host.server().send(e.client, e.channel, e.data);
            }
            platform::sleep_ns(200'000);
        }
    });
    const Address direct = Address::ipv4(127, 0, 0, 1, host.discovery_port());
    // a window that closed before the host thread answered is asked again, and a join waits for its answer up to the budget: no count depends on a host's speed
    std::vector<LanGame> games;
    for (int attempt = 0; attempt < jage::test::kNetworkBudgetMs / 500 && games.empty(); ++attempt) games = lan_discover(Config{}.protocol_id, 500, host.discovery_port(), std::span<const Address>(&direct, 1));
    const bool found = games.size() == 1 && games[0].name == "Classroom" && games[0].address.port == host.game_address().port;
    check(found, "discovery finds the host");
    if (!found) {
        stop = true;
        t.join();
        return;
    }
    constexpr int kJoinGuardMs = jage::test::kNetworkBudgetMs;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    check(!lan_join(games[0], Config{}.protocol_id, 111111, host.discovery_port(), token, kJoinGuardMs), "a wrong join code is refused");
    check(lan_join(games[0], Config{}.protocol_id, 424242, host.discovery_port(), token, kJoinGuardMs), "the join code gets a token");
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
    Client c(link);
    check(connect_udp(c, token), "connects with the LAN token");
    check(echo_round_trips(c, 20, 0) == 20, "plays over the LAN host");
    check(host.joins() == 1 && host.refused_joins() == 1, "one join, one refusal");
    stop = true;
    t.join();
    check(connected.load() == 1, "the host saw the client");
}

namespace {
// A LAN host on the loopback with a thread of its own.
struct RunningHost {
    LanHost host;
    std::atomic<bool> stop{false};
    std::optional<jage::test::Thread> thread;
    explicit RunningHost(LanHostConfig lc) {
        lc.bind = Address::ipv4(127, 0, 0, 1, 0);
        lc.discovery_port = 0;
        lc.join_code = 424242;
        check(host.start(lc), "the LAN host starts");
        thread.emplace([this] {
            while (!stop.load()) {
                host.update(platform::monotonic_ns());
                platform::sleep_ns(200'000);
            }
        });
    }
    ~RunningHost() {
        stop = true;
        thread->join();
    }
    [[nodiscard]] Address search() const { return Address::ipv4(127, 0, 0, 1, host.discovery_port()); }
};
}  // namespace

// Every way a join by address and code ends has its own answer.
JAGE_TEST(lan, a_join_by_address_and_code_says_why_it_ended) {
    LanHostConfig lc;
    lc.max_clients = 1;
    lc.refusal_backoff_ns = 1'000'000;
    RunningHost one(lc);
    LanGame game;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const auto asks = [&](const Address& at, std::uint32_t code, std::uint64_t protocol_id = Config{}.protocol_id, int timeout_ms = jage::test::kNetworkBudgetMs) {
        LanAsk ask;
        ask.host = at;
        ask.protocol_id = protocol_id;
        ask.join_code = code;
        ask.timeout_ms = ask.code_ms = timeout_ms;
        return lan_ask(ask, game, token);
    };
    check(asks(one.search(), 424242, Config{}.protocol_id + 3) == LanAnswer::OtherVersion, "a host of another protocol number");
    check(asks(one.search(), 424243) == LanAnswer::WrongCode, "a wrong code");
    platform::UdpSocket silent;
    platform::SocketAddress own;
    check(Address::ipv4(127, 0, 0, 1, 0).to(own) && silent.open(own), "a port that never answers");
    check(asks(Address::ipv4(127, 0, 0, 1, silent.local_address().port), 424242, Config{}.protocol_id, 400) == LanAnswer::NoAnswer, "nobody answers");
    check(asks(one.search(), 424242) == LanAnswer::Granted && game.max_players == 1 && game.address.port == one.host.game_address().port, "the code is let in");
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
    Client c(link);
    check(connect_udp(c, token), "and connects");
    LanAnswer last = LanAnswer::Granted;
    for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; last != LanAnswer::Full && platform::monotonic_ns() < end;) last = asks(one.search(), 424242);
    check(last == LanAnswer::Full, "a full host");
    std::atomic<bool> stop{true};
    LanAsk stopped;
    stopped.host = one.search();
    stopped.stop = &stop;
    check(lan_ask(stopped, game, token) == LanAnswer::Stopped, "a join that is given up");
    lc.refusal_backoff_ns = lc.refusal_backoff_max_ns = 600'000'000'000;
    RunningHost waits(lc);
    check(asks(waits.search(), 424243) == LanAnswer::WrongCode && asks(waits.search(), 424242, Config{}.protocol_id, 600) == LanAnswer::Waits, "a host that takes no code for a while");
}

namespace {
LanHostConfig standing_host() {
    LanHostConfig lc;
    lc.name = "Loads";
    lc.bind = Address::ipv4(127, 0, 0, 1, 0);
    lc.discovery_port = 0;
    lc.join_code = 424242;
    return lc;
}
}  // namespace

// A host whose thread stands from the moment it listens (a long first frame, a level that loads) is found, lets the code in and refuses the rest in the same words.
JAGE_TEST(lan, a_host_that_stands_answers_a_search_and_a_join) {
    LanHostConfig lc = standing_host();
    lc.refusal_backoff_ns = lc.refusal_backoff_max_ns = 600'000'000'000;
    LanHost host;
    check(host.start(lc), "the LAN host starts");
    const std::int64_t listens = platform::monotonic_ns();
    const Address at = Address::ipv4(127, 0, 0, 1, host.discovery_port());
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    std::vector<LanGame> games;
    LanAnswer version = LanAnswer::Stopped, right = version, wrong = version, after = version;
    std::atomic<bool> stop{false}, ended{false};
    jage::test::Thread guest([&] {
        LanSearch search;
        search.timeout_ms = jage::test::kNetworkBudgetMs;
        search.discovery_port = at.port;
        search.extra = std::span<const Address>(&at, 1);
        std::atomic<bool> found{false};
        search.stop = &found;
        search.changed = [&](std::span<const LanGame> all) {
            games.assign(all.begin(), all.end());
            found = true;
        };
        const auto asks = [&](std::uint32_t code, std::uint64_t protocol_id, std::array<std::uint8_t, kConnectTokenBytes>& into, int code_ms = jage::test::kNetworkBudgetMs / 4) {
            LanGame game;
            LanAsk ask;
            ask.host = at;
            ask.protocol_id = protocol_id;
            ask.join_code = code;
            ask.timeout_ms = jage::test::kNetworkBudgetMs;
            ask.code_ms = code_ms;
            ask.stop = &stop;
            return lan_ask(ask, game, into);
        };
        std::array<std::uint8_t, kConnectTokenBytes> none{};
        right = asks(424242, Config{}.protocol_id, token);
        version = asks(424242, Config{}.protocol_id + 3, none);
        wrong = asks(424243, Config{}.protocol_id, none);
        if (!stop.load()) after = asks(424242, Config{}.protocol_id, none, 600);
        if (!stop.load()) (void)lan_search(search);
        ended = true;
    });
    // no update for 3 s, nor before the guest has every answer
    while (platform::monotonic_ns() < listens + 3'000'000'000 || (!ended.load() && platform::monotonic_ns() < listens + jage::test::kNetworkBudgetNs / 2)) platform::sleep_ns(1'000'000);
    const bool held = ended.load();
    stop = true;
    guest.join();
    check(held && right == LanAnswer::Granted, "the code is let in while the host stands");
    check(version == LanAnswer::OtherVersion && wrong == LanAnswer::WrongCode, "another version and a wrong code have their own answers");
    check(after == LanAnswer::Waits, "the pause after a wrong code holds while the host stands");
    check(games.size() == 1 && games[0].name == "Loads" && games[0].max_players == lc.max_clients, "a search lists the host");
    check(host.joins() == 1 && host.refused_joins() == 1 && host.code_rotations() == 0 && host.join_code() == 424242, "one join and one refusal are counted");
    if (right != LanAnswer::Granted) return;
    std::atomic<bool> over{false};
    jage::test::Thread frames([&] {
        for (; !over.load(); platform::sleep_ns(200'000)) host.update(platform::monotonic_ns());
    });
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
    Client c(link);
    check(connect_udp(c, token), "the token connects once the host runs");
    over = true;
    frames.join();
}

// While nobody answers, the join asks on; told to stop it ends then and not at its own time.
JAGE_TEST(lan, a_join_given_up_while_it_asks_ends) {
    platform::UdpSocket silent;
    platform::SocketAddress own;
    check(Address::ipv4(127, 0, 0, 1, 0).to(own) && silent.open(own), "a port that never answers");
    std::atomic<bool> stop{false}, ended{false};
    LanAnswer answer = LanAnswer::Granted;
    jage::test::Thread guest([&] {
        LanGame game;
        std::array<std::uint8_t, kConnectTokenBytes> token{};
        LanAsk ask;
        ask.host = Address::ipv4(127, 0, 0, 1, silent.local_address().port);
        ask.timeout_ms = jage::test::kNetworkBudgetMs;
        ask.stop = &stop;
        answer = lan_ask(ask, game, token);
        ended = true;
    });
    int asked = 0;
    std::array<std::uint8_t, 1500> buffer{};
    for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs / 4; asked < 200 && platform::monotonic_ns() < end;) {
        platform::SocketAddress from;
        if (silent.wait(10) && silent.recv_from(from, buffer) > 0) ++asked;
    }
    check(asked == 200 && !ended.load(), "it asks again and again");
    const std::int64_t told = platform::monotonic_ns();
    stop = true;
    guest.join();
    check(answer == LanAnswer::Stopped, "a join that is given up");
    jage::test::hang_guard("net.lan a join told to stop, not its own time", static_cast<double>(platform::monotonic_ns() - told) / 1e6, jage::test::kNetworkBudgetMs / 4, "ms");
}

// A host that ends while its answers are under way beside a thread that stands leaves nobody who answers.
JAGE_TEST(lan, a_host_that_ends_while_it_is_asked_answers_nobody) {
    for (int round = 0; round < 3; ++round) {
        LanHostConfig lc = standing_host();
        auto host = std::make_unique<LanHost>();
        check(host->start(lc), "the LAN host starts");
        const Address at = Address::ipv4(127, 0, 0, 1, host->discovery_port());
        const auto asks = [&](int timeout_ms, const std::atomic<bool>* stop) {
            LanGame game;
            std::array<std::uint8_t, kConnectTokenBytes> token{};
            LanAsk ask;
            ask.host = at;
            ask.join_code = 424242;
            ask.timeout_ms = timeout_ms;
            ask.stop = stop;
            return lan_ask(ask, game, token);
        };
        std::atomic<bool> stop{false};
        jage::test::Thread guest([&] {
            while (!stop.load()) (void)asks(jage::test::kNetworkBudgetMs, &stop);
        });
        for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs / 4; host->joins() < 2 && platform::monotonic_ns() < end;) platform::sleep_ns(1'000'000);
        check(host->joins() >= 2, "it answers while its thread stands");
        host.reset();
        stop = true;
        guest.join();
        check(asks(400, nullptr) == LanAnswer::NoAnswer, "nobody answers after its end");
    }
}

// A search hands on what it has with each answer and ends when it is told to.
JAGE_TEST(lan, a_search_reports_each_host_once_and_stops_when_told) {
    LanHostConfig lc;
    lc.name = "One";
    RunningHost one(lc);
    lc.name = "Two";
    RunningHost two(lc);
    const Address extra[] = {one.search(), two.search(), one.search()};
    std::atomic<bool> stop{false};
    std::vector<LanGame> games;
    LanSearch search;
    search.timeout_ms = jage::test::kNetworkBudgetMs;
    search.discovery_port = one.host.discovery_port();
    search.extra = extra;
    search.stop = &stop;
    search.changed = [&](std::span<const LanGame> found) {
        games.assign(found.begin(), found.end());
        if (games.size() == 2) stop = true;
    };
    const std::int64_t start = platform::monotonic_ns();
    check(lan_search(search) && games.size() == 2 && games[0].name != games[1].name, "both hosts, each once");
    jage::test::hang_guard("net.lan a search told to stop, not its own time", static_cast<double>(platform::monotonic_ns() - start) / 1e6, jage::test::kNetworkBudgetMs / 2, "ms");
}

// `jage net`: simulate, profiles, token, connect against a running host, stats, and the usage error.
JAGE_TEST(cli, net_command) {
    const std::string self = platform::executable_path();
    platform::ProcessResult r;
    const std::string_view simulate[] = {"net", "simulate", "--profile", "d21", "--seconds", "2", "--json"};
    check(jage::test::run_process(self, simulate, r) && r.stdout_text.find("\"ok\":true") != std::string::npos, "net simulate --json reports every channel ok");
    const std::string_view profiles[] = {"net", "profiles"};
    check(jage::test::run_process(self, profiles, r) && r.stdout_text.find("d21") != std::string::npos && r.stdout_text.find("hostile") != std::string::npos, "net profiles lists the profiles");
    const Key key = test_key(5);
    const std::string hex_key = hex(key), k = "env:JAGE_TEST_NET_TOKEN_KEY";
    check(platform::set_env("JAGE_TEST_NET_TOKEN_KEY", hex_key), "the token key's variable is set");
    EchoServer host(key);
    const std::string addr = to_string(host.link.local_address());
    // the key itself on the command line is refused and not echoed; the runner that prints a failed command line is not used for it
    const std::string_view raw_token[] = {"net", "token", "--key", hex_key, "--server", addr};
    check(platform::run_process(platform::ProgramClass::Engine, self, raw_token, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("--key takes env:<VARIABLE> or file:<path>") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(hex_key.substr(0, 16)) == std::string::npos,
          "net token refuses a key given as its value and never prints it");
    const std::string named_key = "env:" + hex_key, key_path = "file:" + hex_key;
    const std::string_view named_token[] = {"net", "token", "--key", named_key, "--server", addr};
    check(platform::run_process(platform::ProgramClass::Engine, self, named_token, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("net token: --key: the variable named after env: is not set") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(hex_key.substr(0, 16)) == std::string::npos,
          "net token refuses env:<key>, which a shell expanding $KEY gives, and does not repeat it");
    const std::string_view path_token[] = {"net", "token", "--key", key_path, "--server", addr};
    check(platform::run_process(platform::ProgramClass::Engine, self, path_token, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("net token: --key: no file at the path after file:") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(hex_key.substr(0, 16)) == std::string::npos,
          "and file:<key>");
    const std::string_view raw_stats[] = {"net", "stats", addr, "--key", hex_key};
    check(platform::run_process(platform::ProgramClass::Engine, self, raw_stats, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find(hex_key.substr(0, 16)) == std::string::npos, "so does net stats");
    const std::string budget = std::to_string(jage::test::kNetworkBudgetSeconds);
    const std::string_view connect[] = {"net", "connect", addr, "--key", k, "--messages", "20", "--seconds", budget, "--timeout", budget, "--json"};
    check(jage::test::run_process(self, connect, r) && r.stdout_text.find("\"connected\":true") != std::string::npos && r.stdout_text.find("\"echoed\":20") != std::string::npos, "net connect echoes");
    const std::string_view stats[] = {"net", "stats", addr, "--key", k, "--timeout", budget};
    check(jage::test::run_process(self, stats, r) && r.stdout_text.find("\"connects\":1") != std::string::npos, "net stats queries the host");
    const std::string_view stats_zero[] = {"net", "stats", addr, "--key", k, "--timeout", "0"};
    check(jage::test::run_process(self, stats_zero, r, 2), "net stats refuses a timeout of 0");
    const std::string_view stats_text[] = {"net", "stats", addr, "--key", k, "--timeout", "soon"};
    check(jage::test::run_process(self, stats_text, r, 2), "net stats refuses a timeout that is no number");
    // a host that never answers: the query gives up after its own timeout, which is longer than the default of 2 s
    UdpLink mute;
    check(mute.open(Address::ipv4(127, 0, 0, 1, 0)), "a socket that never answers binds");
    const std::string mute_addr = to_string(mute.local_address());
    const std::string_view stats_unanswered[] = {"net", "stats", mute_addr, "--key", k, "--timeout", "3"};
    const std::int64_t asked = platform::monotonic_ns();
    check(jage::test::run_process(self, stats_unanswered, r, 1) && r.stdout_text.find("no answer") != std::string::npos, "net stats reports a host that does not answer");
    check(platform::monotonic_ns() - asked >= 2'900'000'000, "and waits for the timeout it was given");
    const jage::test::TempDir file_tmp_1("net-token", false);
    const std::string& file = file_tmp_1.path();
    const std::string_view token[] = {"net", "token", "--key", k, "--server", addr, "--client-id", "7", "--out", file};
    std::vector<std::uint8_t> bytes;
    ConnectToken parsed;
    check(jage::test::run_process(self, token, r) && platform::read_file(file, bytes) && parse_connect_token(bytes, parsed) && parsed.servers[0] == host.link.local_address(),
          "net token writes a token for the server");
    check(parsed.key_id == kDefaultTokenKeyId, "net token seals under the key id a server admits by default");
    check(platform::is_key_file(file), "net token writes its token as a file of this user's alone");
#if !defined(_WIN32)
    // a token file and a certificate's key that others may read are refused naming the file and chmod 600, and nothing of them is printed
    const jage::test::TempDir wide_tmp("net-wide", false);
    const std::string& wide = wide_tmp.path();
    check(platform::write_file(wide, bytes) && ::chmod(wide.c_str(), 0644) == 0, "a readable copy of the token is written");
    const std::string_view wide_token[] = {"net", "connect", addr, "--token", wide, "--timeout", "1"};
    check(platform::run_process(platform::ProgramClass::Engine, self, wide_token, r) && r.exit_code == 2 && r.stderr_text.find("net connect: --token: the file at the path given can be read or changed") != std::string::npos &&
              r.stderr_text.find("chmod 600 \"<path>\"") != std::string::npos && r.stderr_text.find(wide) == std::string::npos,
          "net connect refuses a token file others may read and does not repeat its path");
    check(::chmod(wide.c_str(), 0640) == 0 && platform::run_process(platform::ProgramClass::Engine, self, wide_token, r) && r.exit_code == 2 && r.stderr_text.find("can be read or changed by other users") != std::string::npos,
          "and one its group may read");
    const std::string_view wide_cert_key[] = {"net", "host", "--bind", "127.0.0.1:0", "--key", k, "--webtransport", "1", "--cert", "no-such.pem", "--cert-key", wide, "--web-host", "*", "--web-origin", "*", "--seconds", "1"};
    check(platform::run_process(platform::ProgramClass::Engine, self, wide_cert_key, r) && r.exit_code == 2 && r.stderr_text.find("net host: --cert-key: the file at the path given") != std::string::npos,
          "net host refuses a certificate key others may read");
#endif
    const std::string_view claimed[] = {"net", "token", "--key", k, "--server", addr, "--account", "7", "--character", "42", "--game-master", "--out", file};
    PrivateToken opened;
    check(jage::test::run_process(self, claimed, r) && platform::read_file(file, bytes) && parse_connect_token(bytes, parsed) &&
              open_private_token(key, parsed.protocol_id, parsed.expire_unix, parsed.key_id, parsed.nonce, parsed.sealed, opened),
          "net token with claims opens with the key");
    const TokenClaims claims = read_claims(opened.user_data);
    check(claims.account == 7 && claims.character == 42 && claims.flags == kClaimGameMaster, "the sealed claims are account 7, character 42, a game master");
    const std::string over = std::to_string(kMaxTokenExpireSeconds + 1);
    const std::string_view too_long[] = {"net", "token", "--key", k, "--server", addr, "--account", "7", "--expire", over, "--out", file};
    check(jage::test::run_process(self, too_long, r, 2), "net token refuses an expiry over the cap");
    const std::string_view host_args[] = {"net", "host", "--bind", "127.0.0.1:0", "--key", k, "--seconds", "1", "--json"};
    check(jage::test::run_process(self, host_args, r) && r.stdout_text.find("\"clients\":0") != std::string::npos, "net host runs for its seconds and reports");
    const std::string_view load[] = {"net", "load", "--clients", "4", "--seconds", "1", "--json"};
    check(jage::test::run_process(self, load, r) && r.stdout_text.find("\"ok\":true") != std::string::npos && r.stdout_text.find("\"connected\":4") != std::string::npos,
          "net load connects its clients and reports");
    const std::string_view load_zero[] = {"net", "load", "--clients", "0"};
    check(jage::test::run_process(self, load_zero, r, 2), "net load refuses no clients");
    const std::string_view bad[] = {"net", "nonsense"};
    check(jage::test::run_process(self, bad, r, 2), "an unknown subcommand is a usage error");
    check(platform::unset_env("JAGE_TEST_NET_TOKEN_KEY"), "the token key's variable is cleared");
}

// Measured numbers: loopback throughput, UDP latency overhead against raw sockets, AEAD cost per datagram.
JAGE_TEST(bench, throughput_latency) {
    {
        LoopbackHost host;
        LoopbackLink link(host.hub(), 50);
        Client c(link);
        std::int64_t now = 1'000'000;
        check(c.connect(host.token(1), now), "token");
        while (c.state() != ClientState::Connected && now < 2'000'000'000) {
            now += 100'000;
            c.update(now);
            host.server().update(now);
        }
        constexpr std::uint64_t kTotal = 64ull << 20;
        const Bytes m(64 * 1024, 0x5a);
        const auto transfer = [&] {
            std::uint64_t queued = 0, received = 0;
            const std::int64_t start = platform::monotonic_ns(), cpu_start = platform::thread_cpu_ns();
            while (received < kTotal) {
                while (queued < kTotal && c.send(2, m) == SendResult::Queued) queued += m.size();
                now += 100'000;
                c.update(now);
                host.server().update(now);
                Event e;
                while (host.server().poll(e))
                    if (e.kind == Event::Kind::Message) received += e.data.size();
            }
            const double wall_seconds = static_cast<double>(platform::monotonic_ns() - start) / 1e9;
            const double seconds = static_cast<double>(platform::thread_cpu_ns() - cpu_start) / 1e9;  // the one thread runs both ends: its CPU time is the transport's cost
            std::printf("bench: reliable loopback throughput %.1f MB/s of CPU time (64 MiB in %.3f s, %.1f MB/s of wall time in %.3f s, one thread for both ends)\n", static_cast<double>(kTotal) / 1e6 / seconds,
                        seconds, static_cast<double>(kTotal) / 1e6 / wall_seconds, wall_seconds);
            return static_cast<double>(kTotal) / 1e6 / seconds;
        };
#if !defined(JAGE_NET_TEST_SANITIZED)
        jage::test::timing_bound("net.bench reliable throughput", jage::test::Bound::Above, 20, "MB/s of CPU time", transfer);
#else
        (void)transfer();
#endif
    }
    {
        Key key = test_key(8);
        Nonce nonce{};
        std::array<std::uint8_t, kMaxDatagram> buf{}, out{};
        const std::int64_t start = platform::monotonic_ns();
        for (int i = 0; i < 100'000; ++i) {
            nonce[0] = static_cast<std::uint8_t>(i);
            aead_seal(key, nonce, {}, std::span<const std::uint8_t>(buf.data(), kMaxDatagram - kTagBytes), out);
        }
        std::printf("bench: ChaCha20-Poly1305 seal of a 1200-byte datagram %.0f ns\n", static_cast<double>(platform::monotonic_ns() - start) / 100'000);
    }
    {
        platform::UdpSocket a, b;
        platform::SocketAddress lo;
        lo.ip = {127, 0, 0, 1};
        check(a.open(lo) && b.open(lo), "raw sockets");
        std::vector<double> raw;
        std::array<std::uint8_t, 64> m{};
        std::array<std::uint8_t, 1500> in{};
        for (int i = 0; i < 2000; ++i) {
            const std::int64_t t = platform::monotonic_ns();
            check(a.send_to(b.local_address(), m), "send");
            platform::SocketAddress from;
            while (b.recv_from(from, in) <= 0) {}
            check(b.send_to(a.local_address(), m), "echo");
            while (a.recv_from(from, in) <= 0) {}
            raw.push_back(static_cast<double>(platform::monotonic_ns() - t) / 1e3);
        }
        const Key key = test_key(6);
        UdpLink server_link, client_link;
        check(server_link.open(Address::ipv4(127, 0, 0, 1, 0)) && client_link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
        ServerConfig sc;
        sc.token_keys = {{kDefaultTokenKeyId, key}};
        Server server(std::move(sc));
        server.add_link(server_link);
        Client c(client_link);
        check(c.connect(udp_token(key, server_link.local_address(), 1), platform::monotonic_ns()), "token");
        const std::int64_t connect_deadline = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
        while (c.state() != ClientState::Connected && platform::monotonic_ns() < connect_deadline) {
            c.update(platform::monotonic_ns());
            server.update(platform::monotonic_ns());
        }
        check(c.state() == ClientState::Connected, "connects");
        std::sort(raw.begin(), raw.end());
        const auto round_trips = [&] {
            std::vector<double> rtts;
            Event e;
            while (server.poll(e)) {}
            const Bytes ping = numbered(1, 64);
            constexpr std::int64_t kEchoBudget = jage::test::kNetworkBudgetNs;  // a late echo would count as lost and be taken for the next one
            // one thread drives both ends without sleeping: the difference to the raw ping-pong is the transport's own cost
            for (int i = 0; i < 2000 && c.state() == ClientState::Connected; ++i) {
                const std::int64_t t = platform::monotonic_ns();
                (void)c.send(0, ping);
                c.update(t);
                bool echoed = false, back = false;
                while (!echoed && platform::monotonic_ns() - t < kEchoBudget) {
                    server.update(platform::monotonic_ns());
                    while (server.poll(e))
                        if (e.kind == Event::Kind::Message) echoed = server.send(e.client, 0, e.data) == SendResult::Queued;
                }
                server.update(platform::monotonic_ns());
                while (!back && platform::monotonic_ns() - t < kEchoBudget) {
                    c.update(platform::monotonic_ns());
                    while (c.poll(e)) back = back || e.kind == Event::Kind::Message;
                }
                if (back) rtts.push_back(static_cast<double>(platform::monotonic_ns() - t) / 1e3);
            }
            check(rtts.size() == 2000, "every echo returns");
            if (rtts.empty()) return 0.0;
            std::sort(rtts.begin(), rtts.end());
            std::printf("bench: UDP localhost round trip p50 raw %.1f us, transport %.1f us, overhead %.1f us per round trip (p99 %.1f us)\n", raw[raw.size() / 2], rtts[rtts.size() / 2],
                        rtts[rtts.size() / 2] - raw[raw.size() / 2], rtts[rtts.size() * 99 / 100]);
            return rtts[rtts.size() / 2];
        };
        jage::test::timing_bound("net.bench UDP round trip", jage::test::Bound::Below, 5000, "us at the median (a transport round trip on localhost)", round_trips);
    }
}

JAGE_TEST(cli, steam_link_runs_all_three_channels_over_the_impaired_relay) {
    platform::ProcessResult result;
    const std::string_view args[] = {"net", "simulate", "--link", "steam", "--clients", "3", "--profile", "d21", "--seconds", "3", "--json"};
    check(jage::test::run_process(platform::executable_path(), args, result) && result.stdout_text.find("\"transport\":\"steam-fake\"") != std::string::npos
          && result.stdout_text.find("\"ok\":true") != std::string::npos, "three relay clients drain fragmented reliable traffic through loss and delay");
}

JAGE_TEST(udp, relay_fits_one_packet_and_profiles_each_member) {
    RelayLink link(7);
    check(link.max_datagram(RelayLink::address(8)) == kMinDatagram, "reserve the provider frame overhead");
    check(link.admit(8) && link.admit(9), "two peers");
    check(link.measure(8, {81, 900, 42}) && link.measure(9, {15, 100, 19}), "record both routes");
    check(jage::core::latest_value("net.relay.0.ping_ms", true) == 81 &&
          jage::core::latest_value("net.relay.1.ping_ms", true) == 15 &&
          jage::core::latest_value("net.relay.0.loss_ppm", true) == 900 &&
          jage::core::latest_value("net.relay.1.pop", true) == 19, "measurements survive a sibling's update");
}

// A flood of datagrams that carry nothing takes no peer of the direct path for silent: the caller hears that more may wait.
JAGE_TEST(udp, the_relays_direct_path_tells_a_flood_from_an_empty_socket) {
    RelayLink link(7);
    const std::uint16_t port = link.open_udp(Address::ipv4(127, 0, 0, 1, 0), true);
    platform::UdpSocket s;
    platform::SocketAddress lo, target;
    lo.ip = target.ip = {127, 0, 0, 1};
    target.port = port;
    check(port != 0 && s.open(lo), "sockets");
    const std::uint8_t noise[9] = {1};
    for (int i = 0; i < 40; ++i) check(s.send_to(target, noise), "sends noise");
    platform::sleep_ns(50 * kMs);
    Address from;
    std::array<std::uint8_t, kMaxDatagram> buffer{};
    check(link.receive(from, buffer) == platform::kPassedOver, "after 32 of them it says that more may wait");
    check(link.receive(from, buffer) == 0 && link.passed_over() == 40, "then nothing waits, and all are counted");
}

// Every datagram that carries nothing in front of a real one: the server reads on in the same update and counts them.
JAGE_TEST(udp, empty_datagrams_hold_no_client_back) {
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
    ServerConfig sc;
    sc.token_keys = {{0, test_key(9)}};
    Server server(std::move(sc));
    server.add_link(link);
    platform::UdpSocket s;
    platform::SocketAddress lo, target;
    lo.ip = {127, 0, 0, 1};
    check(s.open(lo) && link.local_address().to(target), "socket");
    const std::uint8_t real[3] = {};
    check(send_behind_empty(s, target, 100, real), "a hundred empty datagrams, then one with content");
    server.update(kMs);
    const ServerStats& st = server.stats();
    check(st.dropped_malformed == 1, "the update that found the empty ones reached the one behind them");
    check(st.passed_over == 100 && st.packets_received == 101 && st.packets_dropped == 101, "and counts what it passed over");
}

// A link on which nothing but empty datagrams arrives, without end: an update still ends, and the links behind it are served.
JAGE_TEST(udp, a_flood_without_content_ends_the_reading_of_one_link_at_its_bound) {
    struct Endless final : Link {
        std::uint64_t taken = 0;
        bool send(const Address&, std::span<const std::uint8_t>) override { return true; }
        std::ptrdiff_t receive(Address&, std::span<std::uint8_t>) override {
            taken += platform::kPassedOverPerCall;
            return platform::kPassedOver;
        }
        [[nodiscard]] std::uint64_t passed_over() const noexcept override { return taken; }
        [[nodiscard]] Address local_address() const override { return Address::local(99); }
    } flood;
    LoopbackHub hub;
    LoopbackLink served(hub, 1), other(hub, 2);
    ServerConfig sc;
    sc.token_keys = {{0, test_key(9)}};
    Server server(std::move(sc));
    server.add_link(flood);
    server.add_link(served);
    const std::uint8_t real[3] = {};
    check(other.send(served.local_address(), real), "one datagram waits on the second link");
    server.update(kMs);
    check(flood.taken > 0 && flood.taken <= 16384, "one update takes at most 16384 datagrams from a link, the empty ones included");
    check(server.stats().dropped_malformed == 1, "the second link was read");
}

// A send the relay's direct UDP path fails is named with the OS error and the destination; the relay takes the datagram, so a silent server stays one.
JAGE_TEST(udp, a_failed_send_on_the_relays_direct_path_is_named_and_the_connect_stays_a_silent_server) {
    Address broadcast;
    check(parse_address("255.255.255.255:47999", broadcast), "the broadcast address");
    RelayLink link(7);
    check(link.open_udp(broadcast, false) != 0, "the direct path opens");
    std::array<std::uint8_t, kConnectTokenBytes> grant{};
    grant.fill(3);
    check(link.admit(8, grant), "a member with a direct grant");
    const Address server = RelayLink::address(8);
    TokenRequest r;
    r.client_id = 1;
    r.now_unix = 1;
    r.expire_seconds = 3600;
    r.timeout_seconds = 1;
    r.servers = std::span<const Address>(&server, 1);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    check(issue_connect_token(test_key(1), r, token), "token");
    struct Seen { std::vector<std::string> warnings; } seen;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "platform") static_cast<Seen*>(user)->warnings.emplace_back(d.message);
    }, &seen);
    Client c(link);
    std::int64_t now = 0;
    const bool connecting = c.connect(token, now);
    for (int i = 0; i < 100 && connecting && c.state() != ClientState::Disconnected; ++i) c.update(now += 50'000'000);
    jage::test::install_sink();
    for (const std::string& w : seen.warnings) std::printf("%s\n", w.c_str());
    const jage::platform::SendFailure failure = link.send_failure();
    jage::platform::SocketAddress to;
    check(broadcast.to(to), "a socket address");
    check(connecting && c.state() == ClientState::Disconnected, "the connect gives up unanswered");
    check(failure.kind != jage::platform::SendFailureKind::None && failure.to == to && failure.text.find(" (error ") != std::string::npos,
          "the link names the direct path's failure with its OS error and destination");
    check(seen.warnings.size() == 1 && seen.warnings[0].find(" to 255.255.255.255:47999 failed: " + failure.text) != std::string::npos, "one platform Warning names it");
    const ConnectAttempt& a = c.connect_attempt();
    check(a.cause() == ConnectAttempt::Cause::Silent && a.failed == 0 && a.sent > 0, "the relay took every handshake datagram: a silent server, no local failure");
    check(connect_attempt_text(a).find("handshake datagrams of this client left this machine for " + to_string(server)) != std::string::npos, "the no-server case says they left");
}
