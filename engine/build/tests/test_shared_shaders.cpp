// Compiled shaders through a running cache server (manual 07, "The shared cache").
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../assets/tests/server_fixture.hpp"
#include "jage/build/shared_shaders.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace b = jage::build;
namespace p = jage::platform;
namespace sh = jage::shaders;

namespace {
constexpr const char* kSource = "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(0.125, 0.75, 0.5, 1.0); }\n";

// A client of the server; the store's own limit is the test budget unless a test is about it.
a::CacheServerClient client_of(const std::string& url, int shader_ms = a::testing::kNetworkBudgetMs) {
    a::CacheServerClient client = a::parse_cache_server_file(a::testing::cache_server_file(url));
    client.shader_timeout_ms = shader_ms;
    return client;
}

// A machine with nothing of its own yet: a shader cache and a connection to the server it names.
struct Machine {
    jage::test::TempDir dir{"shared-shaders-machine"};
    std::unique_ptr<sh::SharedStore> store;
    std::string cache = sh::cache_directory();
    explicit Machine(const std::string& url) : Machine(client_of(url)) {}
    explicit Machine(a::CacheServerClient client) : store(b::make_shader_store(std::move(client))) {
        JAGE_CHECK(p::write_text(dir.child("tint.slang"), kSource));
        sh::set_cache_directory(dir.child("cache"));
        sh::set_shared_store(store.get());
    }
    ~Machine() { sh::set_shared_store(nullptr); sh::set_cache_directory(cache); }
    sh::CompileResult compile() const {
        sh::CompileRequest req;
        req.source_path = dir.child("tint.slang");
        req.search_paths = {dir.path()};
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Spirv;
        sh::CompileResult r = sh::compile(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        return r;
    }
    std::vector<std::uint8_t> entry(const sh::CompileResult& r) const {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(dir.child("cache"), sh::key_hex(r.key) + ".bin"), bytes));
        return bytes;
    }
};

std::string server_lines(const std::string& url) { return a::testing::cache_server_file(url) + "shader-timeout " + std::to_string(a::testing::kNetworkBudgetMs) + "\n"; }

// A server that takes every connection and answers it with `head` and then, until the test ends, with a byte each 50 ms, or with nothing.
class OddServer {
public:
    OddServer(std::string head, bool trickle) : head_(std::move(head)), trickle_(trickle) {
        JAGE_CHECK(listener_.listen("127.0.0.1", 0));
        thread_ = std::make_unique<jage::test::Thread>([this] {
            std::vector<std::unique_ptr<p::TcpStream>> held;
            while (!stop_.load()) {
                auto stream = std::make_unique<p::TcpStream>();
                if (listener_.accept(*stream, 50)) {
                    ++taken;
                    if (!head_.empty()) (void)stream->send_all(std::span(reinterpret_cast<const std::uint8_t*>(head_.data()), head_.size()));
                    held.push_back(std::move(stream));
                }
                if (trickle_) for (const auto& s : held) { const std::uint8_t one[1] = {'x'}; (void)s->send_all(one); }
            }
        });
    }
    ~OddServer() { stop_.store(true); thread_->join(); }
    OddServer(const OddServer&) = delete;
    OddServer& operator=(const OddServer&) = delete;
    std::string url() const { return "http://127.0.0.1:" + std::to_string(listener_.port()); }
    std::atomic<int> taken{0};
private:
    std::string head_;
    bool trickle_;
    p::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::unique_ptr<jage::test::Thread> thread_;
};

// The server's stored files: <two hex digits>/<64 hex digits>.
std::vector<std::string> stored_files(const std::string& directory) {
    std::vector<std::string> out;
    std::vector<p::FileInfo> folders, files;
    (void)p::list_directory(directory, folders);
    for (const p::FileInfo& f : folders) {
        const std::string folder = p::join(directory, f.name);
        if (!f.directory || f.name.size() != 2 || !p::list_directory(folder, files)) continue;
        for (const p::FileInfo& e : files) if (e.name.size() == 64) out.push_back(p::join(folder, e.name));
    }
    return out;
}
}  // namespace

JAGE_TEST(shared_shaders, a_clean_machine_takes_the_servers_bytes_and_refuses_damaged_ones) {
    const jage::test::TempDir dir("shared-shaders");
    a::testing::RunningServer server;
    a::CacheServerConfig config;
    config.directory = dir.child("store");
    JAGE_CHECK(server.start(config));
    std::vector<std::uint8_t> made_entry;
    {
        const Machine first(server.url());
        const sh::CompileResult made = first.compile();
        JAGE_CHECK(made.ok && !made.from_cache && server.server().stats().puts == 1);
        made_entry = first.entry(made);
    }
    {
        const Machine second(server.url());
        const sh::CompileResult taken = second.compile();
        JAGE_CHECK(taken.ok && taken.from_shared && second.entry(taken) == made_entry && !made_entry.empty());
        JAGE_CHECK(server.server().stats().puts == 1 && server.server().stats().hits == 1);
    }
    const std::vector<std::string> files = stored_files(config.directory);
    JAGE_CHECK(files.size() == 1);
    if (files.size() != 1) return;
    std::vector<std::uint8_t> bytes, now;
    JAGE_CHECK(p::read_file(files[0], bytes) && !bytes.empty());
    if (bytes.empty()) return;
    bytes.back() ^= 1;
    JAGE_CHECK(p::write_file(files[0], bytes));
    const std::uint64_t refused = sh::shared_stats().refused;
    const Machine third(server.url());
    const sh::CompileResult own = third.compile();
    JAGE_CHECK(own.ok && !own.from_cache && third.entry(own) == made_entry && sh::shared_stats().refused == refused + 1);
    JAGE_CHECK(server.server().stats().puts == 1 && p::read_file(files[0], now) && now == bytes);
}

JAGE_TEST(shared_shaders, a_server_that_is_gone_is_left_alone_and_the_machine_compiles) {
    std::string url;
    {
        const jage::test::TempDir dir("shared-shaders-gone");
        a::testing::RunningServer gone;
        a::CacheServerConfig config;
        config.directory = dir.path();
        JAGE_CHECK(gone.start(config));
        url = gone.url();
    }
    const sh::SharedStats before = sh::shared_stats();
    const Machine machine(url);
    const sh::CompileResult r = machine.compile();
    const sh::SharedStats after = sh::shared_stats();
    JAGE_CHECK(r.ok && !r.from_cache && !machine.entry(r).empty() && !machine.store->answers());
    JAGE_CHECK(after.hits == before.hits && after.misses == before.misses && after.refused == before.refused && after.stored == before.stored);
}

// The program itself: two runs with a cache of their own, the machine's server named by the environment
JAGE_TEST(shared_shaders, two_runs_of_jage_share_a_compile_and_say_so) {
    const jage::test::TempDir dir("shared-shaders-cli");
    a::testing::RunningServer server;
    a::CacheServerConfig config;
    config.directory = dir.child("store");
    const std::string source = dir.child("tint.slang");
    JAGE_CHECK(server.start(config) && p::write_text(source, kSource));
    const auto run = [&](const char* cache) {
        const std::string_view args[] = {"shader-compile", source, "--entry", "fsMain", "--stage", "fragment", "--target", "spirv"};
        const std::pair<std::string, std::string> env[] = {{"JAGE_CACHE_SERVER", server_lines(server.url())}, {"JAGE_SHADER_CACHE", dir.child(cache)}};
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r, {}, env) && r.exit_code == 0);
        return r.stdout_text;
    };
    const std::string first = run("first"), second = run("second");
    std::printf("    %s    %s", first.c_str(), second.c_str());
    JAGE_CHECK(first.find("(shared cache)") == std::string::npos && second.find("(shared cache)") != std::string::npos);
}

// Bug: a project's own server answered for every shader of the machine, whose cache all its projects share.
JAGE_TEST(shared_shaders, a_projects_own_server_is_not_asked_and_off_asks_nobody) {
    const jage::test::TempDir dir("shared-shaders-project");
    a::testing::RunningServer machines, projects;
    a::CacheServerConfig config;
    config.directory = dir.child("machine-store");
    JAGE_CHECK(machines.start(config));
    config.directory = dir.child("project-store");
    JAGE_CHECK(projects.start(config));
    const std::string source = dir.child("tint.slang");
    JAGE_CHECK(p::write_text(source, kSource) && p::write_text(dir.child("cache-server.txt"), server_lines(projects.url())));
    const auto run = [&](const std::string& server, const char* cache) {
        const std::string_view args[] = {"shader-compile", source, "--project", dir.path(), "--entry", "fsMain", "--stage", "fragment", "--target", "spirv"};
        const std::pair<std::string, std::string> env[] = {{"JAGE_CACHE_SERVER", server}, {"JAGE_SHADER_CACHE", dir.child(cache)}};
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r, {}, env) && r.exit_code == 0);
    };
    run("off", "first");
    JAGE_CHECK(machines.server().stats().puts == 0 && projects.server().stats().puts == 0 && projects.server().stats().misses == 0);
    run(server_lines(machines.url()), "second");
    JAGE_CHECK(machines.server().stats().puts == 1 && projects.server().stats().puts == 0 && projects.server().stats().misses == 0);
}

// Bug: a server that took the connection and stayed silent, answered byte by byte or announced gigabytes held the compile for half a minute and longer.
JAGE_TEST(shared_shaders, a_silent_slow_or_huge_answer_costs_seconds_once_and_the_machine_compiles) {
    struct Case { const char* what; std::string head; bool trickle; };
    const Case cases[] = {{"silent", "", false}, {"byte by byte", "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n", true},
                          {"huge", "HTTP/1.1 200 OK\r\nContent-Length: 1073741824\r\n\r\n", false}, {"a refusal", "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n", false}};
    for (const Case& c : cases) {
        const OddServer server(c.head, c.trickle);
        const Machine machine(client_of(server.url(), 1500));
        const std::int64_t began = p::monotonic_ns();
        const sh::CompileResult r = machine.compile();
        const std::int64_t took_ms = (p::monotonic_ns() - began) / 1'000'000;
        std::printf("    %s: %d connection(s)\n", c.what, server.taken.load());
        // the wait ends after 1.5 s; the rest is the compile on a busy machine, far below the 30 s of a derivation's wait
        JAGE_CHECK(jage::test::hang_guard("a compile beside a server that does not answer well", static_cast<double>(took_ms) / 1000, 20, "s"));
        JAGE_CHECK(r.ok && !r.from_cache && !machine.store->answers() && server.taken.load() == 1);
    }
}

// Bug: closing what compiles waited for the server's answer.
JAGE_TEST(shared_shaders, a_stopped_wait_ends_at_once_and_the_server_stays_in_use) {
    const OddServer server("", false);
    const std::unique_ptr<sh::SharedStore> store = b::make_shader_store(client_of(server.url()));
    std::atomic<bool> stop{false}, over{false};
    std::int64_t ended = 0;
    std::vector<std::uint8_t> bytes;
    jage::test::Thread waiting([&] { JAGE_CHECK(!store->fetch(jage::core::sha256(std::string_view("a key")), &stop, bytes)); ended = p::monotonic_ns(); over.store(true); });
    const jage::test::HangDeadline deadline(60.0);
    while (server.taken.load() == 0 && deadline.open()) p::sleep_ns(5'000'000);
    p::sleep_ns(300'000'000);
    const bool early = over.load();
    const std::int64_t stopped = p::monotonic_ns();
    stop.store(true);
    waiting.join();
    JAGE_CHECK(jage::test::hang_guard("the end of a wait for the server after its stop", static_cast<double>(ended - stopped) / 1e9, 10, "s"));
    JAGE_CHECK(!early && store->answers());
}
