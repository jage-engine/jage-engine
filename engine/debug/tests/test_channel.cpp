#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/debug/channel.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace d = jage::debug;
namespace p = jage::platform;

namespace {
struct Echo final : d::Handler {
    std::vector<std::string>* seen = nullptr;
    [[nodiscard]] std::string handle(std::string_view line) override {
        if (seen != nullptr) seen->emplace_back(line);
        return "{\"echo\":" + std::string(line) + "}";
    }
    [[nodiscard]] bool initialized() const override { return true; }
};

d::ChannelOptions options(const std::string& dir, std::vector<std::string>* seen = nullptr) {
    d::ChannelOptions o;
    o.project = "demo";
    o.directory = dir;
    o.make_handler = [seen] { auto h = std::make_unique<Echo>(); h->seen = seen; return h; };
    return o;
}

std::string token_of(const std::string& file) {
    std::string text;
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    if (!p::read_text(file, text) || !jage::core::json::parse(text, v, perr) || v.find("token") == nullptr) return {};
    return v.find("token")->as_string();
}

// Reads one line while the channel pumps; empty when the stream ended or the hang deadline passed.
bool read_line(d::Channel& channel, p::TcpStream& client, std::string& buffer, std::string& line) {
    const jage::test::HangDeadline deadline;
    std::uint8_t chunk[4096];
    while (buffer.find('\n') == std::string::npos && deadline.open()) {
        channel.pump();
        if (!client.wait_readable(10)) continue;
        const std::ptrdiff_t n = client.recv_some(chunk);
        if (n <= 0) return false;
        buffer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
    }
    const std::size_t nl = buffer.find('\n');
    if (nl == std::string::npos) return false;
    line = buffer.substr(0, nl);
    buffer.erase(0, nl + 1);
    return true;
}

// The peer closed the stream while the channel pumped.
bool ends(d::Channel& channel, p::TcpStream& client) {
    const jage::test::HangDeadline deadline;
    std::uint8_t chunk[4096];
    while (deadline.open()) {
        channel.pump();
        if (!client.wait_readable(10)) continue;
        if (client.recv_some(chunk) <= 0) return true;
    }
    return false;
}

// Sets an environment variable for its scope; a failed check in between cannot leave it set for later tests.
struct ScopedEnv {
    std::string name;
    ScopedEnv(std::string n, const std::string& value) : name(std::move(n)) { JAGE_CHECK(p::set_env(name, value)); }
    ~ScopedEnv() { (void)p::unset_env(name); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

std::mutex g_log_mutex;
std::vector<std::string> g_log;
void collect(const jage::core::Diagnostic& diagnostic, void*, void*) {
    if (diagnostic.subsystem != "debug") return;
    const std::lock_guard lock(g_log_mutex);
    g_log.emplace_back(diagnostic.message);
}
struct LogCapture {
    LogCapture() { { const std::lock_guard lock(g_log_mutex); g_log.clear(); } jage::core::set_diagnostic_listener(&collect, nullptr, nullptr); }
    ~LogCapture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    [[nodiscard]] std::vector<std::string> lines() const { const std::lock_guard lock(g_log_mutex); return g_log; }
};
}  // namespace

JAGE_TEST(channel, discovery_files_and_directory_are_owner_only) {
    const jage::test::TempDir tmp("debug-modes");
    const std::string dir = p::join(tmp.path(), "debug"), extra = p::join(tmp.path(), "editor-attach.json");
    d::ChannelOptions o = options(dir);
    o.extra_file = extra;
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    JAGE_CHECK(channel.discovery_file() == p::join(dir, std::to_string(p::current_process_id()) + ".json"));
    JAGE_CHECK(p::is_owner_only(dir) && p::is_owner_only(channel.discovery_file()) && p::is_owner_only(extra));
    JAGE_CHECK(token_of(channel.discovery_file()).size() == 2 * d::kTokenBytes && token_of(extra) == token_of(channel.discovery_file()));
#if !defined(_WIN32)
    struct ::stat st{};
    JAGE_CHECK(::stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
    JAGE_CHECK(::stat(channel.discovery_file().c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    JAGE_CHECK(::stat(extra.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
}

JAGE_TEST(channel, a_directory_others_can_reach_is_refused) {
    const jage::test::TempDir tmp("debug-open-dir");
    const std::string dir = p::join(tmp.path(), "open");
    JAGE_CHECK(p::create_directories(dir));
#if !defined(_WIN32)
    for (const mode_t mode : {mode_t{0755}, mode_t{0750}, mode_t{0701}}) {
        JAGE_CHECK(::chmod(dir.c_str(), mode) == 0);
        d::Channel channel(options(dir));
        std::string error;
        JAGE_CHECK(!channel.start(error) && error.find(dir) != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(dir, std::to_string(p::current_process_id()) + ".json")));
    }
    // JAGE_DEBUG_DIR gets the same check
    {
        const ScopedEnv env("JAGE_DEBUG_DIR", dir);
        JAGE_CHECK(d::discovery_directory() == p::normalize(dir));
        d::Channel channel(options(""));
        std::string error;
        JAGE_CHECK(!channel.start(error) && error.find(dir) != std::string::npos);
    }
    // a link at the folder name is refused and the folder it names keeps its mode
    JAGE_CHECK(::chmod(dir.c_str(), 0755) == 0);
    const std::string link = p::join(tmp.path(), "link");
    JAGE_CHECK(p::create_directory_link(dir, link));
    d::Channel linked(options(link));
    std::string error;
    JAGE_CHECK(!linked.start(error) && error.find(link) != std::string::npos);
    struct ::stat st{};
    JAGE_CHECK(::stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0755);
#endif
}

JAGE_TEST(channel, a_link_at_the_extra_file_is_replaced_not_followed) {
    const jage::test::TempDir tmp("debug-link");
    const std::string victim = p::join(tmp.path(), "victim.txt"), extra = p::join(tmp.path(), "attach.json");
    JAGE_CHECK(p::write_text(victim, "victim"));
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(victim.c_str(), extra.c_str()) == 0);
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.extra_file = extra;
    d::Channel channel(std::move(o));
    std::string error, text;
    JAGE_CHECK(channel.start(error));
    JAGE_CHECK(p::read_text(victim, text) && text == "victim");
    JAGE_CHECK(!p::is_link(extra) && p::is_owner_only(extra) && token_of(extra).size() == 2 * d::kTokenBytes);
#endif
}

// macOS: a folder that hands an access entry on to new files gets no token file, and the refusal names the entry.
JAGE_TEST(channel, an_extra_file_below_an_inheriting_access_entry_is_refused) {
#if defined(__APPLE__)
    const jage::test::TempDir tmp("debug-acl");
    const std::string shared = p::join(tmp.path(), "shared"), extra = p::join(shared, "attach.json");
    JAGE_CHECK(p::create_directories(shared));
    p::ProcessResult r;
    const std::string_view args[] = {"+a", "everyone allow read,write,file_inherit,directory_inherit", shared};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/bin/chmod", args, r) && r.exit_code == 0);
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.extra_file = extra;
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(!channel.start(error) && error.find("access list") != std::string::npos && !p::exists(extra));
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(shared, left) && left.empty());
    // JAGE_DEBUG_DIR below it: the discovery folder inherits the entry and is refused
    const std::string dir = p::join(shared, "debug");
    d::Channel inside(options(dir));
    JAGE_CHECK(!inside.start(error) && error.find(dir) != std::string::npos && !p::exists(p::join(dir, std::to_string(p::current_process_id()) + ".json")));
#endif
}

// Two clients send forty calls of 1 ms at once: a frame runs no more than its budget holds, the clients take turns and each one's calls stay in order.
JAGE_TEST(channel, a_flood_of_calls_keeps_to_the_budget_in_order_and_in_turn) {
    const jage::test::TempDir tmp("debug-budget");
    struct Slow final : d::Handler {
        std::vector<std::string>* seen = nullptr;
        std::int64_t* held = nullptr;
        [[nodiscard]] std::string handle(std::string_view line) override { p::sleep_ns(1'000'000); seen->emplace_back(line); return {}; }
        void held_back(std::int64_t ns) override { *held = std::max(*held, ns); }
        [[nodiscard]] bool initialized() const override { return true; }
    };
    std::vector<std::string> seen;
    std::int64_t held = 0;
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.make_handler = [&] { auto h = std::make_unique<Slow>(); h->seen = &seen; h->held = &held; return h; };
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    p::TcpStream clients[2];
    const std::string token = token_of(channel.discovery_file());
    for (p::TcpStream& client : clients) {
        std::string buffer, line;
        JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000) && client.send_all("{\"attach\":\"" + token + "\"}\n") && read_line(channel, client, buffer, line));
    }
    for (int i = 0; i < 40; ++i) for (int k = 0; k < 2; ++k) JAGE_CHECK(clients[k].send_all("{\"client\":" + std::to_string(k) + ",\"call\":" + std::to_string(i) + "}\n"));
    p::sleep_ns(200'000'000);
    jage::core::FrameBudget budget(4);
    const jage::test::HangDeadline deadline;
    std::size_t most = 0, frames = 0;
    while (seen.size() < 80 && deadline.open()) {
        budget.begin_frame();
        const std::size_t before = seen.size();
        channel.pump(&budget);
        most = std::max(most, seen.size() - before);
        ++frames;
    }
    std::printf("    %zu frames, at most %zu calls in one, the longest wait %.0f ms\n", frames, most, static_cast<double>(held) / 1e6);
    JAGE_CHECK(seen.size() == 80 && most <= 5 && frames >= 16 && held > 0);
    // a budget others use up every frame still lets one call through after eight pumps
    JAGE_CHECK(clients[0].send_all("{\"late\":1}\n"));
    p::sleep_ns(100'000'000);
    std::size_t pumps = 0;
    for (const jage::test::HangDeadline late; seen.size() == 80 && late.open(); ++pumps) {
        budget.begin_frame();
        { const jage::core::FrameBudget::Use other(budget); p::sleep_ns(10'000'000); }
        channel.pump(&budget);
    }
    JAGE_CHECK(pumps == 9 && seen.size() == 81);
    seen.pop_back();
    int next[2] = {0, 0};
    std::size_t turns = 0;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        const int k = seen[i].find("\"client\":0") != std::string::npos ? 0 : 1;
        JAGE_CHECK(seen[i].ends_with("\"call\":" + std::to_string(next[k]++) + "}"));
        turns += i != 0 && seen[i].substr(0, 11) != seen[i - 1].substr(0, 11) ? 1 : 0;
    }
    JAGE_CHECK(turns >= 70);
}

JAGE_TEST(channel, a_wrong_token_is_refused_counted_and_closed) {
    const jage::test::TempDir tmp("debug-token");
    std::vector<std::string> seen;
    d::Channel channel(options(p::join(tmp.path(), "debug"), &seen));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string token = token_of(channel.discovery_file());
    std::string last = token;
    last.back() = last.back() == '0' ? '1' : '0';
    const std::string wrong[] = {last, token.substr(0, token.size() - 1), token + "0"};
    for (const std::string& w : wrong) {
        p::TcpStream client;
        JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
        JAGE_CHECK(client.send_all("{\"attach\":\"" + w + "\"}\n"));
        std::string buffer, line;
        JAGE_CHECK(read_line(channel, client, buffer, line) && line.find("\"attached\":false") != std::string::npos && line.find("demo") == std::string::npos);
        (void)client.send_all("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n");
        JAGE_CHECK(ends(channel, client));
    }
    const d::ChannelStats stats = channel.stats();
    JAGE_CHECK(stats.refused == 3 && stats.token_checks == 3 && stats.authenticated == 0 && seen.empty() && channel.clients() == 0);
}

JAGE_TEST(channel, token_matches_is_the_constant_time_compare) {
    const std::string token(64, 'a');
    JAGE_CHECK(d::token_matches(token, token));
    JAGE_CHECK(!d::token_matches(token.substr(0, 63) + "b", token));
    JAGE_CHECK(!d::token_matches(token.substr(0, 63), token) && !d::token_matches(token + "a", token) && !d::token_matches("", token));
}

JAGE_TEST(channel, a_first_line_over_4_kib_closes_the_client) {
    const jage::test::TempDir tmp("debug-first-line");
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
    JAGE_CHECK(client.send_all(std::string(d::kMaxFirstLine + 1, 'a')));
    JAGE_CHECK(ends(channel, client));
    JAGE_CHECK(channel.stats().dropped_unauthenticated == 1 && channel.stats().token_checks == 0);
}

JAGE_TEST(channel, lines_behind_the_first_wait_for_the_token_check) {
    const jage::test::TempDir tmp("debug-queue");
    std::vector<std::string> seen;
    d::Channel channel(options(p::join(tmp.path(), "debug"), &seen));
    std::string error;
    JAGE_CHECK(channel.start(error));
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
    std::string burst = "{\"attach\":\"" + token_of(channel.discovery_file()) + "\"}\n";
    for (int i = 0; i < 100; ++i) burst += "{\"n\":" + std::to_string(i) + "}\n";
    JAGE_CHECK(client.send_all(burst));
    const jage::test::HangDeadline deadline;
    while (channel.stats().lines_queued_unauthenticated == 0 && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(channel.stats().lines_queued_unauthenticated == 1);
    std::string buffer, line;
    JAGE_CHECK(read_line(channel, client, buffer, line) && line.find("\"attached\":true") != std::string::npos);
    for (int i = 0; i < 100; ++i) JAGE_CHECK(read_line(channel, client, buffer, line) && line == "{\"echo\":{\"n\":" + std::to_string(i) + "}}");
    JAGE_CHECK(seen.size() == 100 && channel.stats().lines_queued_unauthenticated == 1 && channel.clients() == 1);
}

JAGE_TEST(channel, refused_clients_close_without_the_pump_waiting_on_a_reader) {
    const jage::test::TempDir tmp("debug-refused");
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    for (int i = 0; i < 20; ++i) {
        p::TcpStream client;
        JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
        JAGE_CHECK(client.send_all("{\"attach\":\"wrong\"}\n"));
        std::string buffer, line;
        JAGE_CHECK(read_line(channel, client, buffer, line) && line.find("\"attached\":false") != std::string::npos);
        JAGE_CHECK(ends(channel, client));
    }
    const jage::test::HangDeadline deadline;
    while (channel.stats().reader_joins < 20 && deadline.open()) { channel.pump(); p::sleep_ns(1'000'000); }
    const d::ChannelStats stats = channel.stats();
    JAGE_CHECK(stats.refused == 20 && stats.reader_joins == 20);
}

JAGE_TEST(channel, clients_without_a_token_are_capped) {
    const jage::test::TempDir tmp("debug-cap");
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    std::vector<p::TcpStream> clients(d::kMaxUnauthenticated + 1);
    for (p::TcpStream& c : clients) JAGE_CHECK(c.connect("127.0.0.1", channel.port(), 5000));
    const jage::test::HangDeadline deadline;
    while (channel.stats().accepted + channel.stats().refused_at_capacity < clients.size() && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(channel.stats().accepted == d::kMaxUnauthenticated && channel.stats().refused_at_capacity == 1);
}

JAGE_TEST(channel, connections_and_tool_calls_are_logged_without_arguments_or_token) {
    const jage::test::TempDir tmp("debug-log");
    const LogCapture capture;
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string token = token_of(channel.discovery_file());
    {
        p::TcpStream refused;
        JAGE_CHECK(refused.connect("127.0.0.1", channel.port(), 5000) && refused.send_all("{\"attach\":\"wrong\"}\n"));
        std::string buffer, line;
        JAGE_CHECK(read_line(channel, refused, buffer, line) && ends(channel, refused));
    }
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
    JAGE_CHECK(client.send_all("{\"attach\":\"" + token + "\"}\n"));
    std::string buffer, line;
    JAGE_CHECK(read_line(channel, client, buffer, line) && line.find("\"attached\":true") != std::string::npos);
    JAGE_CHECK(client.send_all(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"script.load","arguments":{"path":"/secret/argument.dll"}}})" "\n"));
    JAGE_CHECK(read_line(channel, client, buffer, line));
    client.close();
    const jage::test::HangDeadline deadline;
    while (channel.stats().reader_joins < 2 && deadline.open()) { channel.pump(); p::sleep_ns(1'000'000); }
    const std::vector<std::string> lines = capture.lines();
    const auto count = [&](std::string_view what) {
        int n = 0;
        for (const std::string& l : lines)
            if (l.find(what) != std::string::npos && l.find("127.0.0.1:") != std::string::npos && l.starts_with("127.0.0.1:")) ++n;
        return n;
    };
    JAGE_CHECK(count(" accepted") == 2 && count(" refused: wrong token") == 1 && count(" authenticated") == 1 && count(" closed") == 2);
    JAGE_CHECK(count("client 2 tool call \"script.load\"") == 1 && channel.stats().tool_calls == 1);
    for (const std::string& l : lines) JAGE_CHECK(l.find("secret") == std::string::npos && l.find(token) == std::string::npos);
    // what a list counts names the event, a refusal keeps its address
    std::multiset<std::string> joined;
    for (const std::string& l : lines) joined.insert(d::joined_line(l));
    JAGE_CHECK(joined.count("tool call \"script.load\"") == 1 && joined.count("client accepted") == 2 && joined.count("client closed") == 2 && joined.count("") == 1);
}

// A method written with JSON escapes is the method the handler runs, and it is logged and counted as a tool call.
JAGE_TEST(channel, a_tool_call_with_an_escaped_method_is_logged) {
    const jage::test::TempDir tmp("debug-log-escaped");
    const LogCapture capture;
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000));
    JAGE_CHECK(client.send_all("{\"attach\":\"" + token_of(channel.discovery_file()) + "\"}\n"));
    std::string buffer, line;
    JAGE_CHECK(read_line(channel, client, buffer, line) && line.find("\"attached\":true") != std::string::npos);
    JAGE_CHECK(client.send_all(R"({"jsonrpc":"2.0","id":2,"method":"tools\/call","params":{"name":"scene.list","arguments":{}}})" "\n"));
    JAGE_CHECK(read_line(channel, client, buffer, line));
    JAGE_CHECK(client.send_all(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"scene.list","arguments":{}}})" "\n"));
    JAGE_CHECK(read_line(channel, client, buffer, line));
    int logged = 0;
    for (const std::string& l : capture.lines()) if (l.find("tool call \"scene.list\"") != std::string::npos) ++logged;
    JAGE_CHECK(logged == 2 && channel.stats().tool_calls == 2);
}

JAGE_TEST(channel, one_channel_per_directory_in_a_process) {
    const jage::test::TempDir tmp("debug-one");
    const std::string dir = p::join(tmp.path(), "debug");
    d::Channel first(options(dir));
    std::string error;
    JAGE_CHECK(first.start(error));
    d::Channel second(options(dir));
    JAGE_CHECK(!second.start(error) && error.find(first.discovery_file()) != std::string::npos);
}

JAGE_TEST(channel, discovery_files_go_with_the_channel_unless_another_took_the_name) {
    const jage::test::TempDir tmp("debug-remove");
    const std::string extra = p::join(tmp.path(), "attach.json");
    std::string file;
    {
        d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
        o.extra_file = extra;
        d::Channel channel(std::move(o));
        std::string error;
        JAGE_CHECK(channel.start(error));
        file = channel.discovery_file();
        JAGE_CHECK(p::exists(file) && p::exists(extra));
        JAGE_CHECK(p::write_text(extra, "{\"token\":\"another\"}"));
    }
    JAGE_CHECK(!p::exists(file) && p::exists(extra));
}

JAGE_TEST(channel, a_silent_client_is_dropped_at_the_first_line_deadline_and_frees_its_slot) {
    const jage::test::TempDir tmp("debug-deadline");
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.first_line_deadline_ms = 100;
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    std::vector<p::TcpStream> silent(d::kMaxUnauthenticated);
    for (p::TcpStream& c : silent) JAGE_CHECK(c.connect("127.0.0.1", channel.port(), 5000));
    for (p::TcpStream& c : silent) JAGE_CHECK(ends(channel, c));
    JAGE_CHECK(channel.stats().dropped_unauthenticated == d::kMaxUnauthenticated && channel.stats().refused_at_capacity == 0);
    p::TcpStream next;
    JAGE_CHECK(next.connect("127.0.0.1", channel.port(), 5000) && next.send_all("{\"attach\":\"" + token_of(channel.discovery_file()) + "\"}\n"));
    std::string buffer, line;
    JAGE_CHECK(read_line(channel, next, buffer, line) && line.find("\"attached\":true") != std::string::npos);
    JAGE_CHECK(channel.stats().accepted == d::kMaxUnauthenticated + 1 && channel.stats().refused_at_capacity == 0);
}

// Bug: the time ran from the accept, so a target whose frame took longer dropped a client that was about to prove itself.
JAGE_TEST(channel, the_time_for_the_proof_runs_from_the_challenge_and_only_once) {
    const jage::test::TempDir tmp("debug-proof-time");
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.first_line_deadline_ms = 1000;
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string token = token_of(channel.discovery_file());
    enum class Then : std::uint8_t { Proves, StaysSilent, ChallengesAgain };
    std::uint64_t asked = 0;
    for (const Then then : {Then::Proves, Then::StaysSilent, Then::ChallengesAgain}) {
        p::TcpStream client;
        std::string nonce, buffer, line;
        JAGE_CHECK(d::make_nonce(nonce));
        const std::string challenge = "{\"challenge\":\"" + nonce + "\"}\n";
        JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000) && client.send_all(challenge));
        ++asked;
        const jage::test::HangDeadline deadline;
        while (channel.stats().lines_queued_unauthenticated < asked && deadline.open()) p::sleep_ns(5'000'000);
        if (then != Then::ChallengesAgain) p::sleep_ns(1'200'000'000);  // a frame longer than the time for a line
        JAGE_CHECK(read_line(channel, client, buffer, line));
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        const bool parsed = jage::core::json::parse(line, v, perr) && v.find("challenge") != nullptr;
        JAGE_CHECK(parsed);
        if (!parsed) return;
        if (then == Then::StaysSilent) {
            JAGE_CHECK(ends(channel, client) && channel.stats().dropped_unauthenticated == 1);
            continue;
        }
        ++asked;
        const std::string proof = d::client_proof(token, nonce, v.find("challenge")->as_string());
        JAGE_CHECK(client.send_all(then == Then::Proves ? "{\"proof\":\"" + proof + "\"}\n" : challenge) && read_line(channel, client, buffer, line));
        JAGE_CHECK(line.find(then == Then::Proves ? "\"attached\":true" : "names no proof") != std::string::npos);
        JAGE_CHECK(channel.stats().dropped_unauthenticated == (then == Then::Proves ? 0u : 1u));
    }
    JAGE_CHECK(channel.stats().challenges == 3 && channel.stats().authenticated == 1 && channel.stats().refused == 1);
}

JAGE_TEST(channel, clients_in_all_are_capped) {
    const jage::test::TempDir tmp("debug-cap-all");
    d::Channel channel(options(p::join(tmp.path(), "debug")));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string hello = "{\"attach\":\"" + token_of(channel.discovery_file()) + "\"}\n";
    std::vector<p::TcpStream> clients(d::kMaxClients);
    for (p::TcpStream& c : clients) {
        JAGE_CHECK(c.connect("127.0.0.1", channel.port(), 5000) && c.send_all(hello));
        std::string buffer, line;
        JAGE_CHECK(read_line(channel, c, buffer, line) && line.find("\"attached\":true") != std::string::npos);
    }
    JAGE_CHECK(channel.clients() == d::kMaxClients);
    p::TcpStream extra;
    JAGE_CHECK(extra.connect("127.0.0.1", channel.port(), 5000));
    JAGE_CHECK(ends(channel, extra));
    JAGE_CHECK(channel.stats().refused_at_capacity == 1 && channel.stats().accepted == d::kMaxClients && channel.clients() == d::kMaxClients);
}

JAGE_TEST(channel, a_line_budget_passes_ten_a_second_and_reports_the_rest) {
    constexpr std::int64_t kMs = 1'000'000;
    d::LineBudget refusals(d::kLogLinesPerSecond), connections(d::kLogLinesPerSecond);
    std::uint64_t report = 0;
    int passed = 0;
    for (int i = 0; i < 11; ++i) {
        passed += refusals.admit(i * kMs, report) ? 1 : 0;
        JAGE_CHECK(report == 0);
    }
    JAGE_CHECK(passed == 10 && refusals.suppressed_total() == 1);
    // a flood of connection lines spends its own budget, never the refusals'
    for (int i = 0; i < 100; ++i) (void)connections.admit(i * kMs, report);
    JAGE_CHECK(connections.suppressed_total() == 90 && refusals.suppressed_total() == 1);
    JAGE_CHECK(refusals.flush(500 * kMs) == 0);
    JAGE_CHECK(refusals.admit(1001 * kMs, report) && report == 1);
    JAGE_CHECK(refusals.flush(1500 * kMs) == 0 && refusals.flush(2100 * kMs) == 0);
}

JAGE_TEST(channel, the_hello_names_the_versions_and_another_major_is_refused) {
    const jage::test::TempDir tmp("debug-hello");
    d::ChannelOptions o = options(p::join(tmp.path(), "debug"));
    o.kind = d::TargetKind::Play;
    o.scene = [] { return std::string("harbour"); };
    d::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string token = token_of(channel.discovery_file());
    const auto attach = [&](const std::string& protocol, std::string& line) {
        p::TcpStream client;
        std::string buffer;
        return client.connect("127.0.0.1", channel.port(), 5000) && client.send_all("{\"attach\":\"" + token + "\"" + protocol + "}\n") && read_line(channel, client, buffer, line);
    };
    for (const std::string& protocol : {std::string(",\"protocol\":{\"major\":1,\"minor\":7}"), std::string()}) {
        std::string line;
        JAGE_CHECK(attach(protocol, line) && line.find("\"attached\":true") != std::string::npos);
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        d::Hello hello;
        JAGE_CHECK(jage::core::json::parse(line, v, perr) && v.find("hello") != nullptr && d::parse_hello(*v.find("hello"), hello));
        JAGE_CHECK(hello.major == 1 && hello.minor == 0 && hello.pid == p::current_process_id() && hello.kind == d::TargetKind::Play);
        JAGE_CHECK(hello.engine == jage::core::version_string() && hello.commit == jage::core::build_commit() && hello.schema == d::schema_hash() && hello.schema.size() == 64);
        JAGE_CHECK(hello.project == "demo" && hello.scene == "harbour" && line.find(token) == std::string::npos);
    }
    std::string line;
    JAGE_CHECK(attach(",\"protocol\":{\"major\":2,\"minor\":0}", line) && line.find("\"attached\":false") != std::string::npos && line.find("protocol 2.0 against 1.0") != std::string::npos);
    JAGE_CHECK(line.find("hello") == std::string::npos && line.find("demo") == std::string::npos);
    JAGE_CHECK(attach(",\"protocol\":{\"major\":\"1\"}", line) && line.find("\"attached\":false") != std::string::npos);
    const d::ChannelStats stats = channel.stats();
    JAGE_CHECK(stats.authenticated == 2 && stats.refused_protocol == 1 && stats.refused == 2);
}

JAGE_TEST(channel, a_challenge_gets_the_targets_proof_and_only_the_clients_proof_admits) {
    const jage::test::TempDir tmp("debug-challenge");
    std::vector<std::string> seen;
    d::Channel channel(options(p::join(tmp.path(), "debug"), &seen));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const std::string token = token_of(channel.discovery_file());
    for (const bool honest : {false, true}) {
        p::TcpStream client;
        std::string nonce, buffer, line;
        JAGE_CHECK(d::make_nonce(nonce) && d::is_nonce(nonce));
        JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000) && client.send_all("{\"challenge\":\"" + nonce + "\",\"protocol\":{\"major\":1,\"minor\":0}}\n"));
        JAGE_CHECK(read_line(channel, client, buffer, line));
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(line, v, perr) && v.find("challenge") != nullptr && v.find("proof") != nullptr && line.find("attached") == std::string::npos);
        if (v.find("challenge") == nullptr || v.find("proof") == nullptr) return;
        const std::string target_nonce = v.find("challenge")->as_string();
        JAGE_CHECK(d::is_nonce(target_nonce) && target_nonce != nonce && v.find("proof")->as_string() == d::target_proof(token, nonce, target_nonce));
        JAGE_CHECK(v.find("proof")->as_string() != d::target_proof(token, target_nonce, nonce) && d::client_proof(token, nonce, target_nonce) != d::target_proof(token, nonce, target_nonce));
        const std::string proof = honest ? d::client_proof(token, nonce, target_nonce) : d::target_proof(token, nonce, target_nonce);
        JAGE_CHECK(client.send_all("{\"proof\":\"" + proof + "\"}\n{\"n\":1}\n") && read_line(channel, client, buffer, line));
        JAGE_CHECK(line.find(honest ? "\"attached\":true" : "\"attached\":false") != std::string::npos);
        if (!honest) {
            JAGE_CHECK(line.find("wrong proof") != std::string::npos && ends(channel, client));
            continue;
        }
        JAGE_CHECK(line.find("\"hello\"") != std::string::npos && read_line(channel, client, buffer, line) && line == "{\"echo\":{\"n\":1}}");
    }
    const d::ChannelStats stats = channel.stats();
    JAGE_CHECK(stats.challenges == 2 && stats.refused == 1 && stats.authenticated == 1 && stats.token_checks == 2 && seen.size() == 1);
    // a malformed challenge is refused before the target proves anything
    p::TcpStream client;
    std::string buffer, line;
    JAGE_CHECK(client.connect("127.0.0.1", channel.port(), 5000) && client.send_all("{\"challenge\":\"ABC\"}\n") && read_line(channel, client, buffer, line));
    JAGE_CHECK(line.find("\"attached\":false") != std::string::npos && line.find("proof") == std::string::npos && ends(channel, client));
}
