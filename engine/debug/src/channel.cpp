// The debug channel's transport, discovery files and security rules (manual 44).
#include "jage/debug/channel.hpp"

#include <optional>
#include <iterator>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <set>
#include <span>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/schema/schema.hpp"

namespace jage::debug {
namespace {
using core::json::Object;
using core::json::Value;

constexpr int kPollMs = 200;  // how often the threads look at their stop flags while nothing arrives
constexpr std::int64_t kSecondNs = 1'000'000'000;

enum class State : std::uint8_t { Waiting, Queued, Authenticated, Refused };

std::string utc_now() {
    const std::int64_t wall = platform::wall_ns();
    char base[21];
    platform::format_utc(wall, base);
    char out[32];
    std::snprintf(out, sizeof out, "%.19s.%03dZ", base, static_cast<int>((wall / 1'000'000) % 1000));
    return out;
}

void info(std::string_view text) { core::emit(core::Severity::Info, "debug", text); }

// Connection lines and token decisions have a budget each, so a connect flood cannot hide a refusal or an authentication.
enum class LineKind : std::uint8_t { Connection, Decision };
struct LogLimiter {
    std::mutex mutex;
    LineBudget connections{kLogLinesPerSecond}, decisions{kLogLinesPerSecond};
    std::atomic<std::uint64_t> suppressed_total{0};
    static void report(std::uint64_t n, LineKind kind) {
        if (n > 0) info("suppressed " + std::to_string(n) + (kind == LineKind::Connection ? " connection lines" : " token decision lines"));
    }
    void line(LineKind kind, std::string_view text) {
        const std::lock_guard lock(mutex);
        LineBudget& budget = kind == LineKind::Connection ? connections : decisions;
        std::uint64_t left_out = 0;
        const bool pass = budget.admit(platform::monotonic_ns(), left_out);
        report(left_out, kind);
        if (pass) info(text);
        suppressed_total.store(connections.suppressed_total() + decisions.suppressed_total());
    }
    void flush() {
        const std::lock_guard lock(mutex);
        const std::int64_t now = platform::monotonic_ns();
        report(connections.flush(now), LineKind::Connection);
        report(decisions.flush(now), LineKind::Decision);
    }
};

std::mutex g_files_mutex;
std::set<std::string> g_files;  // the discovery files this process's channels write, by file_key

// One name for a discovery file however its folder is spelled: the folder's links resolved.
std::string file_key(std::string_view file) {
    const std::string path = platform::normalize(file);
    const std::string folder = platform::resolved_path(platform::parent_path(path));
    return folder.empty() ? path : platform::join(folder, platform::file_name(path));
}

std::string hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) { out += kDigits[b >> 4]; out += kDigits[b & 15]; }
    return out;
}

bool send_line(platform::TcpStream& s, std::string_view line) { return s.send_all(line.ends_with('\n') ? std::string(line) : std::string(line) + "\n"); }

// The file still carries this token: it was written by this channel and no other has taken its name since.
void remove_if_ours(const std::string& file, const std::string& token) {
    std::vector<std::uint8_t> bytes;
    Value v;
    core::json::ParseError perr;
    // bounded, no link followed, no wait on a FIFO: a file that is not ours alone is not ours to remove
    if (file.empty() || !platform::read_owner_only_bounded(file, std::uint64_t{1} << 16, bytes)) return;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, perr)) return;
    const Value* t = v.type() == core::json::Type::Object ? v.find("token") : nullptr;
    if (t != nullptr && t->type() == core::json::Type::String && token_matches(t->as_string(), token)) (void)platform::remove_file(file);
}
}  // namespace

struct Channel::Client {
    Shared* shared = nullptr;
    std::uint32_t id = 0;
    platform::TcpStream stream;
    platform::ThreadHandle thread;
    std::string peer;
    std::int64_t waiting_since_ns = 0;  // the accept, then once the challenge sent: the pump writes it before it stores Waiting
    std::atomic<State> state{State::Waiting};
    std::atomic<bool> closing{false};   // the pump closed it
    std::atomic<bool> leaving{false};   // its place is free: set before the peer reads its end, so that a peer that comes back at once finds it
    std::atomic<bool> finished{false};  // the reader no longer touches the client: joining it waits on nothing
    std::unique_ptr<Handler> handler;   // pumping thread only
    std::string client_nonce, target_nonce;  // pumping thread only: a challenge answered, the client's proof awaited
    int major = kProtocolMajor, minor = kProtocolMinor;  // pumping thread only: what the client speaks
    [[nodiscard]] std::string who() const { return peer + " client " + std::to_string(id); }
};

struct Channel::Shared {
    platform::TcpListener listener;
    platform::ThreadHandle accept_thread;
    std::atomic<bool> stop{false};
    mutable std::mutex mutex;
    std::condition_variable decided;  // a first line was answered
    std::vector<std::unique_ptr<Client>> clients;  // the accept thread adds, the pumping thread removes finished ones
    struct Line { std::uint32_t client; std::string text; std::int64_t held_since_ns = 0; };  // held: a pump's budget did not reach it
    std::vector<Line> incoming;
    std::uint32_t next_id = 0, last_served = 0, held_pumps = 0;
    int first_line_deadline_ms = kFirstLineDeadlineMs;
    ChannelStats stats;
    LogLimiter log;
};

namespace {
void set_state(Channel::Shared& s, Channel::Client& c, State state) {
    {
        const std::lock_guard lock(s.mutex);
        c.state.store(state);
    }
    s.decided.notify_all();
}

// Before the token is checked: at most kMaxFirstLine bytes, and one line is queued; the reader then waits for the pump's answer.
bool take_first_line(Channel::Client& c, std::string& buffer, std::string& why) {
    for (;;) {
        const std::size_t nl = buffer.find('\n');
        if (nl == std::string::npos ? buffer.size() > kMaxFirstLine : nl > kMaxFirstLine) { why = "a first line over 4096 bytes"; return false; }
        if (nl == std::string::npos) return true;
        std::string line = buffer.substr(0, nl);
        buffer.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        {
            const std::lock_guard lock(c.shared->mutex);
            c.shared->incoming.push_back(Channel::Shared::Line{c.id, std::move(line)});
            ++c.shared->stats.lines_queued_unauthenticated;
            c.state.store(State::Queued);
        }
        platform::wake_events();
        return true;
    }
}

bool take_lines(Channel::Client& c, std::string& buffer) {
    std::size_t start = 0;
    bool any = false;
    for (std::size_t nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n', start)) {
        std::string line = buffer.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            const std::lock_guard lock(c.shared->mutex);
            c.shared->incoming.push_back(Channel::Shared::Line{c.id, std::move(line)});
            any = true;
        }
        start = nl + 1;
    }
    buffer.erase(0, start);
    if (any) platform::wake_events();
    return buffer.size() <= kMaxLine;
}

void read_client(void* arg) {
    auto* c = static_cast<Channel::Client*>(arg);
    Channel::Shared& s = *c->shared;
    platform::set_current_thread_name("jage-debug-client");
    std::string buffer, why;
    std::uint8_t chunk[4096];
    while (!s.stop.load() && !c->closing.load()) {
        const State state = c->state.load();
        if (state == State::Refused) break;
        if (state == State::Queued) {
            std::unique_lock lock(s.mutex);
            s.decided.wait_for(lock, std::chrono::milliseconds(kPollMs), [&] { return c->state.load() != State::Queued || s.stop.load() || c->closing.load(); });
            continue;
        }
        if (state == State::Waiting) {
            if (!take_first_line(*c, buffer, why)) break;
            if (c->state.load() == State::Queued) continue;
            if (platform::monotonic_ns() - c->waiting_since_ns > std::int64_t{s.first_line_deadline_ms} * 1'000'000) { why = "no first line in time"; break; }
        } else if (!take_lines(*c, buffer)) {
            why = "a line over 16 MiB";
            break;
        }
        if (!c->stream.wait_readable(kPollMs)) continue;
        const std::ptrdiff_t n = c->stream.recv_some(chunk);
        if (n <= 0) break;
        buffer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
    }
    if (!why.empty()) {
        if (c->state.load() != State::Authenticated) { const std::lock_guard lock(s.mutex); ++s.stats.dropped_unauthenticated; }
        s.log.line(LineKind::Connection, c->who() + " dropped: " + why);
    }
    c->leaving.store(true);
    c->stream.shutdown();  // the peer reads its end now; the socket itself closes when the pump destroys the client
    c->finished.store(true);
    platform::wake_events();
}

void accept_clients(void* arg) {
    auto* s = static_cast<Channel::Shared*>(arg);
    platform::set_current_thread_name("jage-debug");
    while (!s->stop.load()) {
        platform::TcpStream stream;
        platform::SocketAddress address{};
        if (!s->listener.accept(stream, kPollMs, &address)) continue;
        const std::string peer = platform::format_address(address);
        std::unique_lock lock(s->mutex);
        std::size_t open = 0, unauthenticated = 0;
        for (const auto& c : s->clients) {
            if (c->leaving.load()) continue;
            ++open;
            const State state = c->state.load();
            if (state == State::Waiting || state == State::Queued) ++unauthenticated;
        }
        if (open >= kMaxClients || unauthenticated >= kMaxUnauthenticated) {
            ++s->stats.refused_at_capacity;
            lock.unlock();
            s->log.line(LineKind::Connection, peer + " refused: " + std::to_string(open) + " clients open, " + std::to_string(unauthenticated) + " without a token");
            continue;
        }
        auto c = std::make_unique<Channel::Client>();
        c->shared = s;
        c->stream = std::move(stream);
        c->stream.set_timeout(kSendTimeoutMs);
        c->peer = peer;
        c->waiting_since_ns = platform::monotonic_ns();
        c->id = ++s->next_id;
        const std::string who = c->who();
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &read_client, c.get(), c->thread)) continue;
        s->clients.push_back(std::move(c));
        ++s->stats.accepted;
        lock.unlock();
        s->log.line(LineKind::Connection, who + " accepted");
    }
}

void close_client(Channel::Shared& s, Channel::Client& c) {
    {
        const std::lock_guard lock(s.mutex);
        c.closing.store(true);
    }
    c.stream.shutdown();
    s.decided.notify_all();
}

// Every line is parsed as the handler parses it, so an escaped method is a tools/call here too; arguments stay out of the log.
void note_tool_call(Channel::Shared& s, const Channel::Client& c, std::string_view line) {
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(line, v, perr) || v.type() != core::json::Type::Object) return;
    const Value* method = v.find("method");
    const Value* params = v.find("params");
    if (method == nullptr || method->type() != core::json::Type::String || method->as_string() != "tools/call") return;
    const Value* name = params != nullptr && params->type() == core::json::Type::Object ? params->find("name") : nullptr;
    std::string tool = "(no name)";
    if (name != nullptr && name->type() == core::json::Type::String) {
        const std::string_view n = name->as_string();
        tool = core::json::write_line(Value(std::string(n.substr(0, core::utf8_prefix(n, 128)))));
        tool.pop_back();  // the line's end
    }
    {
        const std::lock_guard lock(s.mutex);
        ++s.stats.tool_calls;
    }
    info(c.who() + " " + std::string(kToolCall) + tool);
}
}  // namespace

bool LineBudget::admit(std::int64_t now_ns, std::uint64_t& report) noexcept {
    report = flush(now_ns);
    if (lines_ < per_second_) { ++lines_; return true; }
    ++suppressed_;
    ++total_;
    return false;
}

std::uint64_t LineBudget::flush(std::int64_t now_ns) noexcept {
    if (lines_ > 0 && now_ns - window_start_ < kSecondNs) return 0;
    if (lines_ == 0 && suppressed_ == 0) { window_start_ = now_ns; return 0; }
    const std::uint64_t n = suppressed_;
    window_start_ = now_ns;
    lines_ = 0;
    suppressed_ = 0;
    return n;
}

std::string_view kind_name(TargetKind kind) noexcept {
    switch (kind) {
        case TargetKind::Editor: return "editor";
        case TargetKind::Play: return "play";
        case TargetKind::Serve: return "serve";
    }
    return "editor";
}

bool parse_kind(std::string_view name, TargetKind& out) noexcept {
    for (const TargetKind k : {TargetKind::Editor, TargetKind::Play, TargetKind::Serve})
        if (kind_name(k) == name) { out = k; return true; }
    return false;
}

std::string protocol_text(int major, int minor) { return std::to_string(major) + "." + std::to_string(minor); }

std::string schema_hash() {
    const schema::ReadScope scope("debug");
    std::vector<std::pair<std::string_view, std::uint64_t>> types;
    for (const schema::Type* t : schema::types()) types.emplace_back(t->name, schema::layout_fingerprint(*t));
    std::sort(types.begin(), types.end());
    core::Sha256Stream stream;
    for (const auto& [name, fingerprint] : types) {
        stream.update(name);
        stream.update(" " + std::to_string(fingerprint) + "\n");
    }
    return stream.finish().hex();
}

Hello local_hello(TargetKind kind, std::string_view project, std::string_view scene) {
    Hello h;
    h.major = kProtocolMajor;
    h.minor = kProtocolMinor;
    h.engine = std::string(core::version_string());
    h.commit = std::string(core::build_commit());
    h.build = core::game_identity().build;
    h.profile = std::string(core::profile_name());
    h.schema = schema_hash();
    h.pid = platform::current_process_id();
    h.kind = kind;
    h.project = std::string(project);
    h.scene = std::string(scene);
    return h;
}

Value hello_json(const Hello& h) {
    Object o;
    o.emplace_back("protocol", Value(protocol_text(h.major, h.minor)));
    o.emplace_back("engine", Value(h.engine));
    o.emplace_back("commit", Value(h.commit));
    o.emplace_back("build", Value(h.build));
    o.emplace_back("profile", Value(h.profile));
    o.emplace_back("schema", Value(h.schema));
    o.emplace_back("pid", Value(static_cast<std::int64_t>(h.pid)));
    o.emplace_back("kind", Value(std::string(kind_name(h.kind))));
    o.emplace_back("project", Value(h.project));
    o.emplace_back("scene", Value(h.scene));
    return Value(std::move(o));
}

namespace {
bool parse_protocol(std::string_view text, int& major, int& minor) {
    const std::size_t dot = text.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot > 6 || dot + 1 >= text.size() || text.size() - dot - 1 > 6) return false;
    major = 0;
    minor = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == dot) continue;
        if (text[i] < '0' || text[i] > '9') return false;
        int& part = i < dot ? major : minor;
        part = part * 10 + (text[i] - '0');
    }
    return true;
}

std::string string_of(const Value& o, std::string_view key) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}
}  // namespace

bool parse_hello(const Value& v, Hello& out) {
    if (v.type() != core::json::Type::Object) return false;
    const Value* pid = v.find("pid");
    TargetKind kind{};
    if (!parse_protocol(string_of(v, "protocol"), out.major, out.minor) || pid == nullptr || pid->type() != core::json::Type::Int || !parse_kind(string_of(v, "kind"), kind)) return false;
    if (pid->as_int() <= 0 || pid->as_int() > 0xffffffffLL) return false;
    out.pid = static_cast<std::uint32_t>(pid->as_int());
    out.kind = kind;
    out.engine = string_of(v, "engine");
    out.commit = string_of(v, "commit");
    out.build = string_of(v, "build");
    out.profile = string_of(v, "profile");
    out.schema = string_of(v, "schema");
    out.project = string_of(v, "project");
    out.scene = string_of(v, "scene");
    return true;
}

std::string target_proof(std::string_view token, std::string_view client_nonce, std::string_view target_nonce) {
    return core::hmac_sha256(token, "jage-debug target\n" + std::string(client_nonce) + "\n" + std::string(target_nonce)).hex();
}

std::string client_proof(std::string_view token, std::string_view client_nonce, std::string_view target_nonce) {
    return core::hmac_sha256(token, "jage-debug client\n" + std::string(client_nonce) + "\n" + std::string(target_nonce)).hex();
}

bool is_nonce(std::string_view text) noexcept {
    if (text.size() != 2 * kNonceBytes) return false;
    for (const char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool make_nonce(std::string& out) {
    std::uint8_t bytes[kNonceBytes];
    if (!platform::secure_random(bytes)) return false;
    out = hex(bytes);
    return true;
}

bool token_matches(std::string_view presented, std::string_view expected) noexcept {
    return core::constant_time_equal(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(presented.data()), presented.size()),
                                     std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(expected.data()), expected.size()));
}

std::string joined_line(std::string_view line) {
    constexpr std::string_view kClient = " client ";
    std::size_t at = line.find(kClient);
    if (at == std::string_view::npos) return {};
    at += kClient.size();
    const std::size_t number = at;
    while (at < line.size() && line[at] >= '0' && line[at] <= '9') ++at;
    if (at == number || at >= line.size() || line[at] != ' ') return {};
    const std::string_view what = line.substr(at + 1);
    if (what.starts_with(kToolCall)) return std::string(what);
    if (what == "accepted" || what == "closed" || what.starts_with("authenticated, ")) return "client " + std::string(what);
    return {};
}

bool written_here(std::string_view file) {
    const std::string key = file_key(file);
    const std::lock_guard lock(g_files_mutex);
    return g_files.contains(key);
}

std::string discovery_directory() {
    std::string dir;
    if (platform::get_env("JAGE_DEBUG_DIR", dir) && !dir.empty()) return platform::normalize(dir);
    return platform::join(platform::engine_local_data_directory(), "debug");
}

bool prepare_directory(std::string_view directory, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::DebugChannel, directory, platform::EngineFolderOnly{});
    const std::string dir(directory);
    if (dir.empty()) { error = "no discovery directory"; return false; }
    if (!platform::exists(dir) && !platform::is_link(dir) && !platform::create_private_directories(dir)) {
        error = "cannot create " + dir + " as a folder of this user's alone (a link at the name, or a parent that gives it an access list for others)";
        return false;
    }
    if (!platform::is_directory(dir) || !platform::is_owner_only(dir)) {
        error = dir + " is not a directory of this user's alone (a link, another owner, or access for others by mode or access list): the debug channel does not use it";
        return false;
    }
    return true;
}

bool write_private_file(std::string_view path, std::string_view text, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::DebugChannel, platform::parent_path(path), platform::EngineFolderOnly{});
    const std::string tmp = platform::temp_sibling(path);
    if (!platform::create_private(tmp, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) {
        error = platform::exists(tmp) || platform::is_link(tmp) ? "cannot create " + tmp + ": the name is taken"
                                                                : "cannot create " + tmp + " as a file of this user's alone: its folder refuses it or gives new files an access list for others";
        return false;
    }
    std::string why;
    if (!platform::rename(tmp, path, &why)) {
        (void)platform::remove_file(tmp);
        error = "cannot write " + std::string(path) + ": " + why;
        return false;
    }
    return true;
}

Channel::Channel(ChannelOptions options) : options_(std::move(options)), shared_(std::make_unique<Shared>()) {
    shared_->first_line_deadline_ms = options_.first_line_deadline_ms;
}

Channel::~Channel() {
    Shared& s = *shared_;
    s.stop.store(true);
    s.decided.notify_all();
    if (s.accept_thread.joinable) platform::join_thread(s.accept_thread);
    for (auto& c : s.clients) c->stream.shutdown();
    s.decided.notify_all();
    for (auto& c : s.clients) if (c->thread.joinable) platform::join_thread(c->thread);
    s.clients.clear();
    s.listener.close();
    if (!started_) return;
    remove_if_ours(file_, token_);
    remove_if_ours(options_.extra_file, token_);
    const std::lock_guard lock(g_files_mutex);
    g_files.erase(key_);
}

bool Channel::start(std::string& error) {
    if (started_) { error = "the debug channel is open already"; return false; }
    if (!options_.make_handler) { error = "the debug channel has no handler"; return false; }
    const std::string dir = options_.directory.empty() ? discovery_directory() : platform::normalize(options_.directory);
    if (!prepare_directory(dir, error)) return false;
    const std::string file = platform::join(dir, std::to_string(platform::current_process_id()) + ".json");
    const std::string key = file_key(file);
    {
        const std::lock_guard lock(g_files_mutex);
        if (!g_files.insert(key).second) { error = "a debug channel of this process writes " + file + " already"; return false; }
    }
    const auto release = [&] { const std::lock_guard lock(g_files_mutex); g_files.erase(key); };
    std::uint8_t secret[kTokenBytes];
    if (!platform::secure_random(secret)) { release(); error = "no secure random source for the token"; return false; }
    if (!platform::net_init() || !shared_->listener.listen("127.0.0.1", 0)) { release(); error = "cannot listen on 127.0.0.1"; return false; }
    token_ = hex(secret);
    Object o;
    o.emplace_back("protocol", Value(protocol_text(kProtocolMajor, kProtocolMinor)));
    o.emplace_back("pid", Value(static_cast<std::int64_t>(platform::current_process_id())));
    o.emplace_back("kind", Value(std::string(kind_name(options_.kind))));
    o.emplace_back("address", Value(std::string("127.0.0.1")));
    o.emplace_back("port", Value(static_cast<std::int64_t>(shared_->listener.port())));
    o.emplace_back("token", Value(token_));
    o.emplace_back("project", Value(options_.project));
    o.emplace_back("started_utc", Value(utc_now()));
    o.emplace_back("program", Value(platform::executable_path()));
    const std::string text = core::json::write(Value(std::move(o)));
    const auto fail = [&](std::string why) {
        shared_->listener.close();
        remove_if_ours(file, token_);
        remove_if_ours(options_.extra_file, token_);
        release();
        error = std::move(why);
        return false;
    };
    if (!write_private_file(file, text, error)) return fail(error);
    if (!options_.extra_file.empty()) {
        (void)platform::create_directories(std::string(platform::parent_path(options_.extra_file)));
        if (!write_private_file(options_.extra_file, text, error)) return fail(error);
    }
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &accept_clients, shared_.get(), shared_->accept_thread)) return fail("cannot start the debug channel's thread");
    file_ = file;
    key_ = key;
    started_ = true;
    return true;
}

std::uint16_t Channel::port() const noexcept { return shared_->listener.port(); }

std::size_t Channel::clients() const {
    const std::lock_guard lock(shared_->mutex);
    std::size_t n = 0;
    for (const auto& c : shared_->clients)
        if (c->state.load() == State::Authenticated && !c->closing.load() && !c->finished.load()) ++n;
    return n;
}

ChannelStats Channel::stats() const {
    const std::lock_guard lock(shared_->mutex);
    ChannelStats out = shared_->stats;
    out.log_lines_suppressed = shared_->log.suppressed_total.load();
    return out;
}

void Channel::refuse(Client& c, std::string_view error, std::string_view logged) {
    Shared& s = *shared_;
    Object r;
    r.emplace_back("attached", Value(false));
    r.emplace_back("error", Value(std::string(error)));
    {
        const std::lock_guard lock(s.mutex);
        ++s.stats.refused;
    }
    // the answer goes out before the reader may see the refusal and end the stream
    (void)send_line(c.stream, core::json::write_line(Value(std::move(r))));
    set_state(s, c, State::Refused);
    s.log.line(LineKind::Decision, c.who() + " refused: " + std::string(logged));
    close_client(s, c);
}

void Channel::admit(Client& c) {
    Shared& s = *shared_;
    c.handler = options_.make_handler();
    Object r;
    r.emplace_back("attached", Value(true));
    r.emplace_back("project", Value(options_.project));
    r.emplace_back("hello", hello_json(local_hello(options_.kind, options_.project, options_.scene ? options_.scene() : std::string())));
    {
        const std::lock_guard lock(s.mutex);
        ++s.stats.authenticated;
    }
    set_state(s, c, State::Authenticated);
    s.log.line(LineKind::Decision, c.who() + " authenticated, protocol " + protocol_text(c.major, c.minor) + (c.target_nonce.empty() ? ", token" : ", challenge"));
    if (!send_line(c.stream, core::json::write_line(Value(std::move(r))))) close_client(s, c);
}

// A first line {"attach":"<token>"}, or {"challenge":"<nonce>"} answered with the target's proof and then {"proof":"<hex>"}; either may name its protocol.
void Channel::decide(Client& c, std::string_view text) {
    Shared& s = *shared_;
    Value v;
    core::json::ParseError perr;
    const bool object = core::json::parse(text, v, perr) && v.type() == core::json::Type::Object;
    const auto count_check = [&s] { const std::lock_guard lock(s.mutex); ++s.stats.token_checks; };
    if (!c.target_nonce.empty()) {
        const Value* proof = object ? v.find("proof") : nullptr;
        if (proof == nullptr || proof->type() != core::json::Type::String) return refuse(c, "the line after the challenge names no proof", "no proof");
        const bool ok = token_matches(proof->as_string(), client_proof(token_, c.client_nonce, c.target_nonce));
        count_check();
        if (!ok) return refuse(c, "wrong proof", "wrong proof");
        return admit(c);
    }
    const Value* protocol = object ? v.find("protocol") : nullptr;
    if (protocol != nullptr) {
        const Value* major = protocol->find("major");
        const Value* minor = protocol->find("minor");
        const auto whole = [](const Value* n) { return n != nullptr && n->type() == core::json::Type::Int && n->as_int() >= 0 && n->as_int() <= 999999; };
        if (!whole(major) || !whole(minor)) return refuse(c, "a protocol names a whole major and minor", "a malformed protocol");
        c.major = static_cast<int>(major->as_int());
        c.minor = static_cast<int>(minor->as_int());
        if (c.major != kProtocolMajor) {
            {
                const std::lock_guard lock(s.mutex);
                ++s.stats.refused_protocol;
            }
            const std::string why = "protocol " + protocol_text(c.major, c.minor) + " against " + protocol_text(kProtocolMajor, kProtocolMinor);
            return refuse(c, why, why);
        }
    }
    const Value* challenge = object ? v.find("challenge") : nullptr;
    if (challenge != nullptr) {
        if (challenge->type() != core::json::Type::String || !is_nonce(challenge->as_string())) return refuse(c, "a challenge is 64 hex digits", "a malformed challenge");
        std::string nonce;
        if (!make_nonce(nonce)) return refuse(c, "no secure random source", "no secure random source");
        c.client_nonce = challenge->as_string();
        c.target_nonce = std::move(nonce);
        Object r;
        r.emplace_back("challenge", Value(c.target_nonce));
        r.emplace_back("proof", Value(target_proof(token_, c.client_nonce, c.target_nonce)));
        {
            const std::lock_guard lock(s.mutex);
            ++s.stats.challenges;
        }
        if (!send_line(c.stream, core::json::write_line(Value(std::move(r))))) { close_client(s, c); return; }
        c.waiting_since_ns = platform::monotonic_ns();
        set_state(s, c, State::Waiting);
        return;
    }
    const Value* token = object ? v.find("attach") : nullptr;
    if (token == nullptr || token->type() != core::json::Type::String) return refuse(c, "the first line names no token", "no token");
    const bool ok = token_matches(token->as_string(), token_);
    count_check();
    if (!ok) return refuse(c, "wrong token", "wrong token");
    admit(c);
}

constexpr std::uint32_t kMostHeldPumps = 8;  // then one call runs, whatever else used the budget up

void Channel::pump(core::FrameBudget* budget) {
    if (!started_) return;
    JAGE_PROFILE_ZONE("debug.pump", "debug");
    Shared& s = *shared_;
    std::vector<Shared::Line> lines;
    std::vector<Client*> clients;
    {
        const std::lock_guard lock(s.mutex);
        lines.swap(s.incoming);
        for (auto& c : s.clients) clients.push_back(c.get());
    }
    while (!lines.empty()) {
        // the clients in turn: the next one after the one served last, with its oldest line
        const auto turn = [&](const Shared::Line& l) { return l.client - s.last_served - 1; };
        auto next = lines.begin();
        for (auto l = lines.begin(); l != lines.end(); ++l) if (turn(*l) < turn(*next)) next = l;
        if (budget != nullptr && budget->spent() && s.held_pumps < kMostHeldPumps) {
            ++s.held_pumps;
            const std::int64_t now = platform::monotonic_ns();
            for (Shared::Line& l : lines) if (l.held_since_ns == 0) l.held_since_ns = now;
            {
                const std::lock_guard lock(s.mutex);
                s.incoming.insert(s.incoming.begin(), std::make_move_iterator(lines.begin()), std::make_move_iterator(lines.end()));
            }
            platform::wake_events();  // the loop does not sleep on them
            break;
        }
        const Shared::Line line = std::move(*next);
        lines.erase(next);
        s.held_pumps = 0;
        s.last_served = line.client;
        std::optional<core::FrameBudget::Use> use;
        if (budget != nullptr) use.emplace(*budget);
        Client* c = nullptr;
        for (Client* k : clients) if (k->id == line.client) c = k;
        if (c == nullptr || c->closing.load() || c->finished.load()) continue;
        const State state = c->state.load();
        if (state == State::Queued) {
            decide(*c, line.text);
            continue;
        }
        if (state != State::Authenticated || c->handler == nullptr) continue;
        note_tool_call(s, *c, line.text);
        if (line.held_since_ns != 0) c->handler->held_back(platform::monotonic_ns() - line.held_since_ns);
        const std::string response = c->handler->handle(line.text);
        if (!response.empty() && !send_line(c->stream, response)) close_client(s, *c);
    }
    for (Client* c : clients) {
        if (c->closing.load() || c->finished.load() || c->state.load() != State::Authenticated || c->handler == nullptr) continue;
        std::optional<core::FrameBudget::Use> use;
        if (budget != nullptr) use.emplace(*budget);
        for (const std::string& response : c->handler->poll())
            if (!send_line(c->stream, response)) { close_client(s, *c); break; }
    }
    s.log.flush();
    // a finished reader is joined at once; a live one is never waited on here
    std::vector<std::unique_ptr<Client>> gone;
    {
        const std::lock_guard lock(s.mutex);
        for (std::size_t i = 0; i < s.clients.size();) {
            if (!s.clients[i]->finished.load()) { ++i; continue; }
            gone.push_back(std::move(s.clients[i]));
            s.clients.erase(s.clients.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    for (auto& c : gone) {
        if (c->thread.joinable) platform::join_thread(c->thread);
        {
            const std::lock_guard lock(s.mutex);
            ++s.stats.reader_joins;
        }
        s.log.line(LineKind::Connection, c->who() + " closed");
    }
}

void Channel::broadcast(std::string_view line) {
    if (!started_) return;
    std::vector<Client*> clients;
    {
        const std::lock_guard lock(shared_->mutex);
        for (auto& c : shared_->clients) clients.push_back(c.get());
    }
    for (Client* c : clients) {
        if (c->state.load() != State::Authenticated || c->closing.load() || c->finished.load() || c->handler == nullptr || !c->handler->initialized()) continue;
        if (!send_line(c->stream, line)) close_client(*shared_, *c);
    }
}

}  // namespace jage::debug
