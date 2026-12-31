// The open editor's MCP endpoint and the stdio bridge of `jage mcp --attach` (manual 14, "Attach").
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/debug/targets.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

constexpr int kPollMs = 200;  // how often the bridge looks at its stop flag while nothing arrives
constexpr int kAttachWaitMs = 10000;  // an editor answers between frames, also while it loads a project
constexpr std::int64_t kRestartWaitNs = std::int64_t{600} * 1'000'000'000, kRestartGraceNs = std::int64_t{10} * 1'000'000'000;
constexpr std::string_view kRestarting = "notifications/jage/restarting";  // from the editor to the bridge, never on to the client
constexpr std::string_view kReopened = "jage-bridge-reopened";             // the id of the bridge's own initialize

bool send_line(platform::TcpStream& s, std::string_view line) { return s.send_all(std::string(line) + "\n"); }

// Splits the bytes that arrived into lines; the rest waits for its newline.
template <typename F>
void take_lines(std::string& buffer, F&& on_line) {
    std::size_t start = 0;
    for (std::size_t nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n', start)) {
        std::string line = buffer.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) on_line(std::move(line));
        start = nl + 1;
    }
    buffer.erase(0, start);
}

class McpHandler final : public debug::Handler {
public:
    McpHandler(Session& session, const std::string& docs_root, ToolSurface surface, std::uint32_t number, const McpAllowance& allowance,
               std::shared_ptr<const platform::ResolvedRoot> start)
        : mcp_(session, surface, allowance) {
        mcp_.docs_root = docs_root;
        mcp_.set_start_project(std::move(start));
        mcp_.take_seat(number);
    }
    [[nodiscard]] std::string handle(std::string_view line) override { return mcp_.handle(line); }
    void held_back(std::int64_t ns) override { mcp_.held_back_ns = ns; }
    [[nodiscard]] bool initialized() const override { return mcp_.initialized(); }
    [[nodiscard]] std::vector<std::string> poll() override { return mcp_.poll(); }
private:
    McpServer mcp_;
};
}  // namespace

AttachServer::AttachServer(Session& session, std::string docs_root, std::string discovery_file, ToolSurface surface, McpAllowance allowance)
    : session_(session), docs_root_(std::move(docs_root)), file_(std::move(discovery_file)), surface_(surface), allowance_(std::move(allowance)) {}

AttachServer::~AttachServer() = default;

bool AttachServer::start(std::string& error) {
    debug::ChannelOptions options;
    options.kind = debug::TargetKind::Editor;
    options.project = session_.project_folder();
    options.extra_file = file_;
    start_ = session_.resolved_root();
    options.make_handler = [this] { return std::make_unique<McpHandler>(session_, docs_root_, surface_, ++seats_, allowance_, start_); };
    options.scene = [this] { const OpenDocument* d = session_.active(); return d != nullptr ? d->name : std::string(); };
    channel_ = std::make_unique<debug::Channel>(std::move(options));
    if (!channel_->start(error)) { channel_.reset(); return false; }
    session_.start_jobs();
    session_.walk_in_background = true;
    streamed_ = session_.console().empty() ? 0 : session_.console().back().sequence;
    return true;
}

std::uint16_t AttachServer::port() const noexcept { return channel_ ? channel_->port() : 0; }

std::size_t AttachServer::clients() const { return channel_ ? channel_->clients() : 0; }

void AttachServer::pump(core::FrameBudget* budget) {
    if (!channel_) return;
    channel_->pump(budget);
    // every console entry since the last pump goes to every initialised client
    const std::vector<ConsoleEntry>& console = session_.console();
    std::size_t first = console.size();
    while (first > 0 && console[first - 1].sequence > streamed_) --first;
    for (std::size_t i = first; i < console.size(); ++i) channel_->broadcast(mcp_log_notification(console[i].severity, console[i].subsystem, console[i].message));
    if (!console.empty()) streamed_ = std::max(streamed_, console.back().sequence);
}

std::string default_attach_file() { return platform::join(platform::engine_local_data_directory(), "editor-attach.json"); }

void AttachServer::announce_restart(const std::string& state_file) {
    if (!channel_) return;
    const Value notice(Object{{"jsonrpc", Value("2.0")}, {"method", Value(std::string(kRestarting))}, {"params", Value(Object{{"file", Value(platform::absolute_path(file_))}, {"project", Value(session_.project_folder())}, {"state", Value(state_file)}})}});
    channel_->broadcast(core::json::write_line(notice));
}

namespace {
struct Bridge {
    platform::TcpStream stream;  // read by the reader alone, sent to and replaced under `sending`
    std::mutex sending, answers;
    std::string file;         // the discovery file the target answers through
    std::string project;      // the one the restarted target opens
    std::string token;        // of the target attached to now
    std::string initialize;   // the client's own, sent again to the editor after a restart
    struct Asked { std::string id, line; bool refused = false; };
    std::vector<Asked> pending;        // the requests without their response yet, in their order, under `answers`
    std::uint64_t attached = 1;        // one more with each target
    std::atomic<bool> stop{false};
};

Value parsed_object(std::string_view line) {
    Value v;
    core::json::ParseError perr;
    return core::json::parse(line, v, perr) && v.type() == core::json::Type::Object ? v : Value(Object{});
}
std::string member(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == core::json::Type::String ? x->as_string() : std::string(); }
// The id of a request (a method and an id) or of a response (an id and a result or an error); empty for any other line.
std::string id_of(const Value& v, bool request) {
    const Value* id = v.find("id");
    return id != nullptr && (v.find("method") != nullptr) == request ? core::json::write_line(*id) : std::string();
}
void to_client(std::string_view line) { (void)std::fwrite(line.data(), 1, line.size(), stdout); (void)std::fputc('\n', stdout); }

// A client's session on a new target, then the requests the old one did not start; under `sending`, before any newer line.
bool open_again(Bridge& b, platform::TcpStream& to) {
    const std::lock_guard held(b.answers);
    const bool opens = std::ranges::any_of(b.pending, [&](const Bridge::Asked& a) { return a.line == b.initialize; });
    if (!b.initialize.empty() && !opens) {
        Value hello = parsed_object(b.initialize);
        hello.set("id", Value(std::string(kReopened)));
        if (!send_line(to, core::json::write_line(hello)) || !send_line(to, R"({"jsonrpc":"2.0","method":"notifications/initialized"})")) return false;
    }
    for (Bridge::Asked& a : b.pending) {
        if (!send_line(to, a.line)) return false;
        a.refused = false;
    }
    return true;
}

// A restart that was cancelled after all: the target that refused the requests takes them now.
void ask_again(Bridge& b) {
    const std::unique_lock sending(b.sending, std::try_to_lock);
    if (!sending.owns_lock()) return;
    const std::lock_guard held(b.answers);
    for (Bridge::Asked& a : b.pending) if (a.refused) { a.refused = false; (void)send_line(b.stream, a.line); }
}

// The restarted target behind the same file, with the client's session opened again; `state` is there until it is up or has failed.
bool attach_again(Bridge& b, const std::string& state, std::string& rest) {
    std::int64_t gone = 0;
    for (const std::int64_t begin = platform::monotonic_ns(); !b.stop.load() && platform::monotonic_ns() - begin < kRestartWaitNs; platform::sleep_ns(100'000'000)) {
        const std::int64_t now = platform::monotonic_ns();
        if (platform::exists(state)) gone = 0;
        else if (gone == 0) gone = now;
        else if (now - gone > kRestartGraceNs) return false;
        debug::Discovery d;
        debug::Attached a;
        std::string error;
        if (!debug::read_discovery(b.file, d, error) || d.token == b.token || platform::normalize(d.project) != platform::normalize(b.project)) continue;
        if (!debug::attach_to(d, a, error, kAttachWaitMs)) continue;
        const std::lock_guard held(b.sending);
        if (!open_again(b, a.stream)) continue;
        a.stream.set_timeout(0);
        b.stream = std::move(a.stream);
        b.token = d.token;
        rest = std::move(a.rest);
        ++b.attached;
        return true;
    }
    return false;
}

// the editor's lines to stdout; the editor closing ends the bridge, whatever stdin does, and a restart does not
void bridge_out(void* arg) {
    auto* b = static_cast<Bridge*>(arg);
    std::string buffer, state;
    std::uint8_t chunk[4096];
    while (!b->stop.load()) {
        take_lines(buffer, [&](std::string line) {
            const Value v = parsed_object(line);
            if (member(v, "method") == kRestarting) {
                if (const Value* p = v.find("params"); p != nullptr && p->type() == core::json::Type::Object) { state = member(*p, "state"); b->file = member(*p, "file"); b->project = member(*p, "project"); }
                return;
            }
            if (v.find("method") == nullptr && member(v, "id") == kReopened) return;
            if (const std::string id = id_of(v, false); !id.empty()) {
                const Value* e = v.find("error");
                const Value* code = e != nullptr ? e->find("code") : nullptr;
                const std::lock_guard held(b->answers);
                if (const auto it = std::ranges::find(b->pending, id, &Bridge::Asked::id); it != b->pending.end()) {
                    if (code != nullptr && code->type() == core::json::Type::Int && code->as_int() == kNotRun) { it->refused = true; return; }
                    b->pending.erase(it);
                }
            }
            to_client(line);
        });
        (void)std::fflush(stdout);
        if (!b->stream.wait_readable(kPollMs)) { if (state.empty()) ask_again(*b); continue; }
        const std::ptrdiff_t n = b->stream.recv_some(chunk);
        if (n > 0) { buffer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n)); continue; }
        buffer.clear();
        int code = 0;
        if (!state.empty()) {
            {
                const std::lock_guard held(b->sending);
                b->stream.close();
            }
            if (attach_again(*b, state, buffer)) {
                state.clear();
                to_client(mcp_log_notification(core::Severity::Info, "editor", "attached to the restarted editor: the undo history starts empty, and the tools are those of its engine"));
                continue;
            }
            if (b->stop.load()) return;
            core::emit(core::Severity::Error, "debug", "the editor did not come back after its restart");
            code = 1;
        }
        (void)std::fflush(stdout);
        assets::DerivationCache::remove_process_hold_files();  // _Exit runs no destructor, so no PinScope removes its file
        platform::exit_now(code);  // the editor closed: the session it served is over
    }
}

// One line of the client to the target there is; while the target restarts the line waits for the next one.
void bridge_in(Bridge& b, const std::string& line) {
    const Value v = parsed_object(line);
    const std::string id = id_of(v, true);
    for (std::uint64_t tried = 0;; platform::sleep_ns(20'000'000)) {
        const std::lock_guard held(b.sending);
        if (tried == b.attached || !b.stream.open()) continue;
        tried = b.attached;
        if (!id.empty()) { const std::lock_guard noted(b.answers); b.pending.push_back({id, line, false}); }
        if (send_line(b.stream, line)) {
            if (member(v, "method") == "initialize") b.initialize = line;
            return;
        }
        const std::lock_guard noted(b.answers);
        if (const auto it = std::ranges::find(b.pending, id, &Bridge::Asked::id); it != b.pending.end()) b.pending.erase(it);
    }
}
}  // namespace

int attach_mcp_stdio(std::string_view target) {
    const auto fail = [](const std::string& why) { core::emit(core::Severity::Error, "debug", why); return 1; };
    debug::Discovery d;
    std::string error;
    const std::string spec = target.empty() ? default_attach_file() : std::string(target);
    if (!debug::resolve_target(spec, debug::discovery_directory(), d, error)) return fail("no target to attach to: " + error);
    debug::Attached a;
    if (!debug::attach_to(d, a, error, kAttachWaitMs)) return fail("the attach to " + d.file + " failed: " + error);
    Bridge b;
    b.stream = std::move(a.stream);
    b.file = d.file;
    b.token = d.token;
    b.stream.set_timeout(0);  // the bridge waits on the target as long as it lives
    take_lines(a.rest, [](std::string line) { to_client(line); });
    std::fflush(stdout);
    platform::ThreadHandle out;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &bridge_out, &b, out)) return 1;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty() || line.find_first_not_of(" \t\r") == std::string::npos) continue;
        bridge_in(b, line);
    }
    // stdin ended: the answers to what was asked still come (a piped script closes stdin after its last request)
    const auto owed = [&] { const std::lock_guard held(b.answers); return !b.pending.empty(); };
    for (int waited = 0; owed() && waited < 600; ++waited) platform::sleep_ns(100'000'000);
    b.stop.store(true);
    platform::join_thread(out);
    return 0;
}

}  // namespace jage::editor
