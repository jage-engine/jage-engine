#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/debug/channel.hpp"
#include "jage/debug/targets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#else
#include <sys/stat.h>
#endif

namespace d = jage::debug;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
struct Echo final : d::Handler {
    [[nodiscard]] std::string handle(std::string_view line) override { return std::string(line); }
    [[nodiscard]] bool initialized() const override { return true; }
};

d::ChannelOptions options(const std::string& dir, d::TargetKind kind = d::TargetKind::Editor, std::string project = "/projects/demo") {
    d::ChannelOptions o;
    o.kind = kind;
    o.project = std::move(project);
    o.directory = dir;
    o.make_handler = [] { return std::make_unique<Echo>(); };
    o.scene = [] { return std::string("main"); };
    return o;
}

// Pumps a channel on a thread of its own while the test lists or attaches on its main thread.
struct Pumping {
    d::Channel& channel;
    std::atomic<bool> stop{false};
    p::ThreadHandle thread;
    explicit Pumping(d::Channel& c) : channel(c) { JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{1} << 20, &run, this, thread)); }
    ~Pumping() { stop.store(true); if (thread.joinable) p::join_thread(thread); }
    Pumping(const Pumping&) = delete;
    Pumping& operator=(const Pumping&) = delete;
    static void run(void* arg) {
        auto* self = static_cast<Pumping*>(arg);
        while (!self->stop.load()) { self->channel.pump(); p::sleep_ns(1'000'000); }
    }
};

std::string discovery_text(std::uint32_t pid, std::uint16_t port, std::string_view token, std::string_view project = "/projects/alpha", std::string_view address = "127.0.0.1") {
    j::Object o;
    o.emplace_back("protocol", j::Value("1.0"));
    o.emplace_back("pid", j::Value(static_cast<std::int64_t>(pid)));
    o.emplace_back("kind", j::Value("editor"));
    o.emplace_back("address", j::Value(std::string(address)));
    o.emplace_back("port", j::Value(static_cast<std::int64_t>(port)));
    o.emplace_back("token", j::Value(std::string(token)));
    o.emplace_back("project", j::Value(std::string(project)));
    o.emplace_back("started_utc", j::Value("2026-11-28T00:00:00.000Z"));
    return j::write(j::Value(std::move(o)));
}

std::string write_discovery(const std::string& dir, std::uint32_t pid, std::uint16_t port, std::string_view token, std::string_view project = "/projects/alpha") {
    std::string error;
    JAGE_CHECK(d::prepare_directory(dir, error));
    const std::string file = p::join(dir, std::to_string(pid) + ".json");
    JAGE_CHECK(d::write_private_file(file, discovery_text(pid, port, token, project), error));
    return file;
}

const std::string kToken(64, 'b');

bool read_line(p::TcpStream& s, std::string& buffer, std::string& line, int timeout_ms) {
    const std::int64_t until = p::monotonic_ns() + std::int64_t{timeout_ms} * 1'000'000;
    std::uint8_t chunk[4096];
    while (buffer.find('\n') == std::string::npos) {
        const std::int64_t left = (until - p::monotonic_ns()) / 1'000'000;
        if (left <= 0 || !s.wait_readable(static_cast<int>(left))) return false;
        const std::ptrdiff_t n = s.recv_some(chunk);
        if (n <= 0) return false;
        buffer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
    }
    const std::size_t nl = buffer.find('\n');
    line = buffer.substr(0, nl);
    buffer.erase(0, nl + 1);
    return true;
}

// A process on a port a discovery file names: it does not hold the file's token, or it holds it and lies about its pid, or it refuses.
struct FakeTarget {
    enum class Mode : std::uint8_t { WrongProof, OldReply, Refuses, Honest, BadNonce, Flood, Silent };
    Mode mode;
    std::uint32_t hello_pid = 0;
    int hello_major = d::kProtocolMajor;
    std::string project = "/projects/alpha";
    p::TcpListener listener;
    p::ThreadHandle thread;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::vector<std::string> received;
    std::atomic<int> connections{0};
    explicit FakeTarget(Mode m, std::uint32_t pid = 0) : mode(m), hello_pid(pid) {
        JAGE_CHECK(p::net_init() && listener.listen("127.0.0.1", 0));
        JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{1} << 20, &run, this, thread));
    }
    ~FakeTarget() { stop.store(true); if (thread.joinable) p::join_thread(thread); }
    FakeTarget(const FakeTarget&) = delete;
    FakeTarget& operator=(const FakeTarget&) = delete;
    [[nodiscard]] std::vector<std::string> lines() { const std::lock_guard lock(mutex); return received; }
    void serve(p::TcpStream& s) {
        std::string buffer, line;
        if (!read_line(s, buffer, line, 5000)) return;
        { const std::lock_guard lock(mutex); received.push_back(line); }
        j::Value v;
        j::ParseError perr;
        const std::string nc = j::parse(line, v, perr) && v.find("challenge") != nullptr ? v.find("challenge")->as_string() : std::string();
        if (mode == Mode::Silent) { (void)read_line(s, buffer, line, 5000); return; }
        if (mode == Mode::Refuses) { (void)s.send_all("{\"attached\":false,\"error\":\"protocol 1.0 against 2.0\"}\n"); return; }
        if (mode == Mode::Flood) { (void)s.send_all(std::string(d::kMaxReplyLine + 4096, 'a')); (void)read_line(s, buffer, line, 3000); return; }
        if (mode == Mode::BadNonce) { (void)s.send_all("{\"challenge\":\"" + std::string(64, 'G') + "\",\"proof\":\"" + d::target_proof(kToken, nc, std::string(64, 'G')) + "\"}\n"); }
        if (mode == Mode::OldReply) { (void)s.send_all("{\"attached\":true,\"project\":\"x\"}\n"); }
        std::string ns;
        JAGE_CHECK(d::make_nonce(ns));
        if (mode != Mode::OldReply && mode != Mode::BadNonce) {
            const std::string proof = d::target_proof(mode == Mode::Honest ? kToken : std::string(64, 'f'), nc, ns);
            (void)s.send_all("{\"challenge\":\"" + ns + "\",\"proof\":\"" + proof + "\"}\n");
        }
        if (!read_line(s, buffer, line, 500)) return;
        { const std::lock_guard lock(mutex); received.push_back(line); }
        if (mode != Mode::Honest || line.find(d::client_proof(kToken, nc, ns)) == std::string::npos) return;
        d::Hello h = d::local_hello(d::TargetKind::Editor, project, "fake");
        h.pid = hello_pid;
        h.major = hello_major;
        j::Object r;
        r.emplace_back("attached", j::Value(true));
        r.emplace_back("hello", d::hello_json(h));
        (void)s.send_all(j::write_line(j::Value(std::move(r))));
    }
    static void run(void* arg) {
        auto* self = static_cast<FakeTarget*>(arg);
        while (!self->stop.load()) {
            p::TcpStream s;
            if (!self->listener.accept(s, 50)) continue;
            ++self->connections;
            self->serve(s);
        }
    }
};

// A live process of this user that is not this one: `jage mcp` waits on its stdin.
struct LiveChild {
    p::Process process;
    LiveChild() {
        const std::string_view args[] = {"mcp"};
        JAGE_CHECK(process.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
    }
    ~LiveChild() { process.close_stdin(); (void)process.wait(30000); }
    LiveChild(const LiveChild&) = delete;
    LiveChild& operator=(const LiveChild&) = delete;
};

struct ScopedEnv {
    std::string name;
    ScopedEnv(std::string n, const std::string& value) : name(std::move(n)) { JAGE_CHECK(p::set_env(name, value)); }
    ~ScopedEnv() { (void)p::unset_env(name); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

// Grants others read access to a file: mode 0644, or on Windows an access entry for Everyone beside the owner's.
bool open_for_others(const std::string& file) {
#if defined(_WIN32)
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length > 0 ? length : 1), L'\0');
    if (length <= 0 || ::MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, wide.data(), length) <= 0) return false;
    PACL old_acl = nullptr, new_acl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetNamedSecurityInfoW(wide.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_acl, nullptr, &sd) != ERROR_SUCCESS) return false;
    BYTE everyone[SECURITY_MAX_SID_SIZE];
    DWORD everyone_size = sizeof everyone;
    if (::CreateWellKnownSid(WinWorldSid, nullptr, everyone, &everyone_size) == 0) { ::LocalFree(sd); return false; }
    EXPLICIT_ACCESS_W entry{};
    entry.grfAccessPermissions = GENERIC_READ;
    entry.grfAccessMode = GRANT_ACCESS;
    entry.grfInheritance = NO_INHERITANCE;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    entry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(everyone);
    const bool ok = ::SetEntriesInAclW(1, &entry, old_acl, &new_acl) == ERROR_SUCCESS &&
                    ::SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, new_acl, nullptr) == ERROR_SUCCESS;
    if (new_acl != nullptr) ::LocalFree(new_acl);
    ::LocalFree(sd);
    return ok;
#else
    return ::chmod(file.c_str(), 0644) == 0;
#endif
}
}  // namespace

JAGE_TEST(targets, a_live_channel_is_listed_with_its_hello) {
    const jage::test::TempDir tmp("targets-live");
    const std::string dir = p::join(tmp.path(), "debug");
    d::Channel channel(options(dir, d::TargetKind::Serve));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const Pumping pumping(channel);
    std::vector<d::Target> targets;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1);
    if (targets.size() != 1) return;
    const d::Target& t = targets[0];
    JAGE_CHECK(t.problem.empty() && t.answered && t.pid == p::current_process_id() && t.hello.pid == t.pid && t.file == channel.discovery_file());
    JAGE_CHECK(t.hello.major == d::kProtocolMajor && t.hello.minor == d::kProtocolMinor && t.hello.kind == d::TargetKind::Serve);
    JAGE_CHECK(t.hello.engine == jage::core::version_string() && t.hello.commit == jage::core::build_commit() && t.hello.schema == d::schema_hash() && t.hello.schema.size() == 64);
    JAGE_CHECK(t.hello.project == "/projects/demo" && t.hello.scene == "main" && t.hello.profile == jage::core::profile_name());
    const std::string text = j::write(d::targets_json(targets));
    JAGE_CHECK(text.find("\"protocol\": \"1.0\"") != std::string::npos && text.find("\"address\": \"127.0.0.1:" + std::to_string(channel.port()) + "\"") != std::string::npos);
    JAGE_CHECK(text.find("problem") == std::string::npos && d::targets_text(targets).find("  serve  protocol 1.0  127.0.0.1:") != std::string::npos);
    JAGE_CHECK(channel.stats().challenges == 1 && channel.stats().authenticated == 1);
    // the own process is answered from its file when the listing does not connect to it
    JAGE_CHECK(d::list_targets(dir, targets, error) && targets.size() == 1 && targets[0].answered && targets[0].problem.empty() && channel.stats().challenges == 1);
}

JAGE_TEST(targets, a_file_of_a_gone_process_is_listed_and_removed) {
    const jage::test::TempDir tmp("targets-gone");
    const std::string dir = p::join(tmp.path(), "debug");
    p::Process gone;
    const std::string_view args[] = {"version"};
    JAGE_CHECK(gone.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args) && gone.wait(30000) == 0);
    const std::string file = write_discovery(dir, gone.pid(), 1, kToken);
    std::vector<d::Target> targets;
    std::string error;
    JAGE_CHECK(d::list_targets(dir, targets, error) && targets.size() == 1 && !targets[0].answered);
    JAGE_CHECK(targets.size() == 1 && targets[0].problem == "the process is gone; its file was removed" && targets[0].pid == gone.pid());
    JAGE_CHECK(!p::exists(file));
    // a numeric file that is no discovery file is listed and kept, whatever its pid
    std::string error2;
    const std::string other = p::join(dir, std::to_string(gone.pid()) + ".json");
    JAGE_CHECK(d::write_private_file(other, "{\"unrelated\":true}", error2));
    JAGE_CHECK(d::list_targets(dir, targets, error) && targets.size() == 1 && targets[0].problem.find("is not a discovery file") != std::string::npos && p::exists(other));
    JAGE_CHECK(p::remove_file(other));
    // a file of this process's pid that no channel of it wrote is stale too
    const std::string own = write_discovery(dir, p::current_process_id(), 1, kToken);
    JAGE_CHECK(d::list_targets(dir, targets, error) && targets.size() == 1 && !targets[0].problem.empty() && !p::exists(own));
}

JAGE_TEST(targets, a_live_channel_is_its_own_by_every_name_of_its_folder) {
    const jage::test::TempDir tmp("targets-link");
    const std::string real = p::join(tmp.path(), "real"), link = p::join(tmp.path(), "link");
    JAGE_CHECK(p::create_directories(real) && p::create_directory_link("real", link));
    for (const auto& [opened, listed] : {std::pair(link, real), std::pair(real, link)}) {
        d::Channel channel(options(p::join(opened, "debug")));
        std::string error;
        JAGE_CHECK(channel.start(error));
        std::vector<d::Target> targets;
        JAGE_CHECK(d::list_targets(p::join(listed, "debug"), targets, error) && targets.size() == 1 && targets[0].answered && targets[0].problem.empty());
        JAGE_CHECK(p::exists(channel.discovery_file()));
        d::Channel second(options(p::join(listed, "debug")));
        JAGE_CHECK(!second.start(error) && error.find("already") != std::string::npos);
    }
    const std::string file = std::to_string(p::current_process_id()) + ".json";
    JAGE_CHECK(!d::written_here(p::join(real, "debug/" + file)) && !d::written_here(p::join(link, "debug/" + file)));
}

JAGE_TEST(targets, a_file_others_can_read_is_listed_and_never_connected_to) {
    const jage::test::TempDir tmp("targets-open-file");
    const std::string dir = p::join(tmp.path(), "debug"), other = p::join(tmp.path(), "other");
    d::Channel channel(options(other));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const Pumping pumping(channel);
    const std::string file = write_discovery(dir, p::current_process_id(), channel.port(), kToken);
    JAGE_CHECK(open_for_others(file) && !p::is_owner_only(file));
    std::vector<d::Target> targets;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1);
    JAGE_CHECK(targets.size() == 1 && !targets[0].answered && targets[0].problem.find("not this user's alone") != std::string::npos);
    d::Discovery found;
    JAGE_CHECK(!d::resolve_target(std::to_string(p::current_process_id()), dir, found, error) && error.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(!d::resolve_target(file, dir, found, error) && error.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(channel.stats().accepted == 0 && p::exists(file));
}

// macOS: a 0600 file of this user with an access entry for others is refused on its descriptor and never connected to.
JAGE_TEST(targets, a_discovery_file_with_an_access_entry_is_never_attached) {
#if defined(__APPLE__)
    const jage::test::TempDir tmp("targets-acl-file");
    const std::string dir = p::join(tmp.path(), "debug"), other = p::join(tmp.path(), "other");
    d::Channel channel(options(other));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const Pumping pumping(channel);
    const std::string file = write_discovery(dir, p::current_process_id(), channel.port(), kToken);
    p::ProcessResult r;
    const std::string_view args[] = {"+a", "everyone allow read,write", file};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/bin/chmod", args, r) && r.exit_code == 0);
    struct ::stat st{};
    JAGE_CHECK(::stat(file.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(!p::read_owner_only_bounded(file, d::kMaxDiscoveryBytes, bytes));
    d::Discovery found;
    JAGE_CHECK(!d::resolve_target(file, dir, found, error) && error.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(!d::resolve_target(std::to_string(p::current_process_id()), dir, found, error) && error.find("not this user's alone") != std::string::npos);
    std::vector<d::Target> targets;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1 && !targets[0].answered && targets[0].problem.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(channel.stats().accepted == 0 && p::exists(file));
#endif
}

JAGE_TEST(targets, a_squatter_on_the_port_fails_the_token_proof_and_never_sees_the_token) {
    const jage::test::TempDir tmp("targets-squatter");
    const std::string dir = p::join(tmp.path(), "debug");
    for (const FakeTarget::Mode mode : {FakeTarget::Mode::WrongProof, FakeTarget::Mode::OldReply}) {
        FakeTarget squatter(mode);
        const std::string file = write_discovery(dir, p::current_process_id(), squatter.listener.port(), kToken);
        d::Discovery found;
        std::string error;
        JAGE_CHECK(d::resolve_target(file, dir, found, error));
        d::Attached attached;
        JAGE_CHECK(!d::attach_to(found, attached, error) && error.find("did not prove the token") != std::string::npos);
        std::vector<d::Target> targets;
        JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1 && !targets[0].answered && targets[0].problem.find("did not prove the token") != std::string::npos);
        const std::vector<std::string> lines = squatter.lines();
        JAGE_CHECK(squatter.connections.load() == 2 && lines.size() == 2);
        for (const std::string& l : lines) JAGE_CHECK(l.find("\"challenge\"") != std::string::npos && l.find(kToken) == std::string::npos && l.find("proof") == std::string::npos);
    }
}

JAGE_TEST(targets, a_hello_naming_another_pid_is_a_problem) {
    const jage::test::TempDir tmp("targets-pid");
    const std::string dir = p::join(tmp.path(), "debug");
    FakeTarget liar(FakeTarget::Mode::Honest, p::current_process_id() + 1);
    (void)write_discovery(dir, p::current_process_id(), liar.listener.port(), kToken);
    std::vector<d::Target> targets;
    std::string error;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1);
    JAGE_CHECK(targets.size() == 1 && !targets[0].answered && targets[0].problem == "the hello names pid " + std::to_string(p::current_process_id() + 1) + ", the file pid " + std::to_string(p::current_process_id()));
}

JAGE_TEST(targets, a_refused_hello_is_a_problem) {
    const jage::test::TempDir tmp("targets-refused");
    const std::string dir = p::join(tmp.path(), "debug");
    FakeTarget refusing(FakeTarget::Mode::Refuses);
    (void)write_discovery(dir, p::current_process_id(), refusing.listener.port(), kToken);
    std::vector<d::Target> targets;
    std::string error;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1);
    JAGE_CHECK(targets.size() == 1 && !targets[0].answered && targets[0].problem == "the target refused: protocol 1.0 against 2.0");
}

JAGE_TEST(targets, resolve_takes_a_pid_a_unique_name_or_a_file_and_refuses_two) {
    const jage::test::TempDir tmp("targets-resolve");
    const std::string dir = p::join(tmp.path(), "debug");
    d::Channel channel(options(dir));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const LiveChild child;
    FakeTarget other(FakeTarget::Mode::Honest, child.process.pid());
    const std::string other_file = write_discovery(dir, child.process.pid(), other.listener.port(), kToken);
    std::vector<d::Target> targets;
    JAGE_CHECK(d::list_targets(dir, targets, error) && targets.size() == 2);
    if (targets.size() != 2) return;
    JAGE_CHECK(targets[0].pid < targets[1].pid && targets[0].problem.empty() && targets[1].problem.empty());
    d::Discovery found;
    JAGE_CHECK(!d::resolve_target("editor", dir, found, error) && error.find(std::to_string(p::current_process_id())) != std::string::npos &&
               error.find(std::to_string(child.process.pid())) != std::string::npos && error.find("give the pid") != std::string::npos);
    JAGE_CHECK(d::resolve_target(std::to_string(child.process.pid()), dir, found, error) && found.pid == child.process.pid() && found.file == other_file);
    JAGE_CHECK(d::resolve_target("alpha", dir, found, error) && found.pid == child.process.pid());
    JAGE_CHECK(d::resolve_target("demo", dir, found, error) && found.pid == p::current_process_id());
    JAGE_CHECK(d::resolve_target(channel.discovery_file(), dir, found, error) && found.pid == p::current_process_id());
    JAGE_CHECK(!d::resolve_target("serve", dir, found, error) && error.find("no live debug target named serve") != std::string::npos);
    JAGE_CHECK(!d::resolve_target("4294967296", dir, found, error));
}

// Two editors with their own discovery files: jage debug targets lists both, jage mcp --attach <pid> reaches the one it names, a kind both share is refused.
JAGE_TEST(targets, two_editors_are_listed_and_attached_by_pid) {
    const jage::test::TempDir tmp("targets-editors");
    const std::string dir = p::join(tmp.path(), "debug");
    const ScopedEnv env("JAGE_DEBUG_DIR", dir);
    p::Process editors[2];
    std::uint32_t pids[2] = {};
    for (int i = 0; i < 2; ++i) {
        const std::string attach_file = p::join(tmp.path(), "attach-" + std::to_string(i) + ".json"), log = p::join(tmp.path(), "editor-" + std::to_string(i) + ".log");
        const std::string_view args[] = {"editor", "--headless", "--attach", "--attach-file", attach_file, "--log", log, "--log-stdout"};
        JAGE_CHECK(editors[i].start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
        std::string out;
        JAGE_CHECK(editors[i].read_until(out, "jage mcp --attach", 60000));
        pids[i] = editors[i].pid();
    }
    p::ProcessResult listed;
    const std::string_view list_args[] = {"debug", "targets", "--json", "--dir", dir};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, list_args, listed) && listed.exit_code == 0);
    j::Value v;
    j::ParseError perr;
    JAGE_CHECK(j::parse(listed.stdout_text, v, perr) && v.find("targets") != nullptr && v.find("targets")->as_array().size() == 2);
    if (v.find("targets") == nullptr || v.find("targets")->as_array().size() != 2) return;
    std::uint32_t listed_pids[2] = {};
    for (std::size_t i = 0; i < 2; ++i) {
        const j::Value& t = v.find("targets")->as_array()[i];
        listed_pids[i] = static_cast<std::uint32_t>(t.find("pid")->as_int());
        JAGE_CHECK(t.find("problem") == nullptr && t.find("kind")->as_string() == "editor" && t.find("protocol")->as_string() == "1.0" && t.find("engine")->as_string() == jage::core::version_string());
    }
    JAGE_CHECK(listed_pids[0] == std::min(pids[0], pids[1]) && listed_pids[1] == std::max(pids[0], pids[1]));
    p::ProcessResult two;
    const std::string_view kind_args[] = {"mcp", "--attach", "editor"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, kind_args, two) && two.exit_code == 1 && two.stderr_text.find(std::to_string(pids[0])) != std::string::npos && two.stderr_text.find(std::to_string(pids[1])) != std::string::npos);
    for (int i = 0; i < 2; ++i) {
        p::Process client;
        const std::string pid = std::to_string(pids[i]);
        const std::string_view args[] = {"mcp", "--attach", pid};
        JAGE_CHECK(client.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
        std::string out;
        JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && client.read_until(out, "\"id\":1", 30000) && out.find("\"serverInfo\"") != std::string::npos);
        JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"window.quit\",\"arguments\":{}}}\n"));
        JAGE_CHECK(editors[i].wait(60000) == 0 && client.wait(30000) == 0);
        JAGE_CHECK(!p::exists(p::join(dir, pid + ".json")));
    }
}

// The bridge of jage mcp --attach forwards nothing to a process that does not prove the token, and reads no file others can read.
JAGE_TEST(targets, the_bridge_refuses_a_squatter_and_a_file_others_can_read) {
    const jage::test::TempDir tmp("targets-bridge");
    const std::string dir = p::join(tmp.path(), "debug");
    const ScopedEnv env("JAGE_DEBUG_DIR", dir);
    FakeTarget squatter(FakeTarget::Mode::OldReply);
    const std::string file = write_discovery(dir, p::current_process_id(), squatter.listener.port(), kToken);
    p::ProcessResult r;
    const std::string_view args[] = {"mcp", "--attach", file};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 1 && r.stderr_text.find("did not prove the token") != std::string::npos);
    for (const std::string& l : squatter.lines()) JAGE_CHECK(l.find(kToken) == std::string::npos);
    JAGE_CHECK(!squatter.lines().empty());
    JAGE_CHECK(open_for_others(file));
    const int before = squatter.connections.load();
    const std::string pid = std::to_string(p::current_process_id());
    const std::string_view by_pid[] = {"mcp", "--attach", pid};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, by_pid, r) && r.exit_code == 1 && r.stderr_text.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 1 && r.stderr_text.find("not this user's alone") != std::string::npos);
    JAGE_CHECK(squatter.connections.load() == before);
}

// A target that takes the connection and sends nothing is busy, not gone: its kind and its project still name it.
JAGE_TEST(targets, a_target_that_does_not_answer_in_time_is_still_found_by_name) {
    const jage::test::TempDir tmp("targets-busy");
    const std::string dir = p::join(tmp.path(), "debug");
    const LiveChild other;
    FakeTarget busy(FakeTarget::Mode::Silent);
    const std::string file = write_discovery(dir, other.process.pid(), busy.listener.port(), kToken);
    for (const std::string_view spec : {"editor", "alpha"}) {
        d::Discovery found;
        std::string error;
        JAGE_CHECK(d::resolve_target(spec, dir, found, error) && found.file == file);
    }
    d::Discovery found;
    d::Attached attached;
    std::string error;
    JAGE_CHECK(d::read_discovery(file, found, error));
    JAGE_CHECK(!d::attach_to(found, attached, error, 50) && attached.unanswered && error.ends_with("no answer"));
    JAGE_CHECK(!d::resolve_target("game", dir, found, error) && error.find("no live debug target") != std::string::npos);
}

// resolve by pid reads <dir>/<pid>.json only from a directory of this user's alone, as the listing does.
JAGE_TEST(targets, resolve_by_pid_refuses_a_directory_others_can_reach) {
    const jage::test::TempDir tmp("targets-open-dir");
    const std::string dir = p::join(tmp.path(), "debug");
    const std::string file = write_discovery(dir, p::current_process_id(), 1, kToken);
    d::Discovery found;
    std::string error;
    JAGE_CHECK(d::resolve_target(std::to_string(p::current_process_id()), dir, found, error));
#if defined(_WIN32)
    JAGE_CHECK(open_for_others(dir));
#else
    JAGE_CHECK(::chmod(dir.c_str(), 0755) == 0);
#endif
    JAGE_CHECK(!d::resolve_target(std::to_string(p::current_process_id()), dir, found, error) && error.find("not this user's alone") != std::string::npos && error.find(dir) != std::string::npos);
    JAGE_CHECK(p::exists(file));
}

// What the client refuses of a target or a file: a hello of another major after a valid proof, an answer over 64 KiB, a malformed nonce,
// an address that is not loopback, a file that names another pid than its name.
JAGE_TEST(targets, the_client_refuses_a_bad_answer_or_file) {
    const jage::test::TempDir tmp("targets-bad");
    const std::string dir = p::join(tmp.path(), "debug");
    const auto attach_error = [&](FakeTarget& fake) {
        const std::string file = write_discovery(dir, p::current_process_id(), fake.listener.port(), kToken);
        d::Discovery found;
        d::Attached attached;
        std::string error;
        JAGE_CHECK(d::read_discovery(file, found, error));
        JAGE_CHECK(!d::attach_to(found, attached, error));
        return error;
    };
    {
        FakeTarget major(FakeTarget::Mode::Honest, p::current_process_id());
        major.hello_major = 2;
        JAGE_CHECK(attach_error(major) == "the target speaks protocol 2.0 against 1.0");
    }
    {
        FakeTarget flood(FakeTarget::Mode::Flood);
        JAGE_CHECK(attach_error(flood).find("over 64 KiB") != std::string::npos);
    }
    {
        FakeTarget bad(FakeTarget::Mode::BadNonce);
        JAGE_CHECK(attach_error(bad).find("did not prove the token") != std::string::npos);
        for (const std::string& l : bad.lines()) JAGE_CHECK(l.find("proof") == std::string::npos);
    }
    std::string error;
    JAGE_CHECK(d::prepare_directory(dir, error));
    const std::string remote = p::join(dir, std::to_string(p::current_process_id()) + ".json");
    JAGE_CHECK(d::write_private_file(remote, discovery_text(p::current_process_id(), 1, kToken, "/projects/alpha", "10.0.0.1"), error));
    d::Discovery found;
    JAGE_CHECK(!d::read_discovery(remote, found, error) && error.find("other than 127.0.0.1") != std::string::npos);
    JAGE_CHECK(d::write_private_file(remote, discovery_text(p::current_process_id() + 1, 1, kToken), error));
    std::vector<d::Target> targets;
    JAGE_CHECK(d::list_targets(dir, targets, error, true) && targets.size() == 1);
    JAGE_CHECK(targets.size() == 1 && targets[0].problem == "the file names pid " + std::to_string(p::current_process_id() + 1) && p::exists(remote));
}
