// The client side of the debug channel: discovery files, the handshake in which the target proves the token, the listing (manual 44, "Targets").
#include "jage/debug/targets.hpp"

#include <algorithm>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::debug {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::int64_t kMaxPid = 0x7fffffff;  // a pid_t; kill() reads a negative one as a process group
constexpr std::string_view kNotOwnerOnly = "is not this user's alone (a link, another owner, or access for others): it is not used";

std::string string_of(const Value& o, std::string_view key) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

// "<digits>.json" names a pid; anything else in the directory is not a discovery file.
bool pid_of_name(std::string_view name, std::uint32_t& pid) {
    if (!name.ends_with(".json")) return false;
    const std::string_view digits = name.substr(0, name.size() - 5);
    if (digits.empty() || digits.size() > 10 || digits.front() == '0') return false;
    std::uint64_t n = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (n > static_cast<std::uint64_t>(kMaxPid)) return false;
    pid = static_cast<std::uint32_t>(n);
    return true;
}

bool all_digits(std::string_view text) { return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }); }

// One line within the deadline; the bytes after it stay in `buffer`.
bool read_line(platform::TcpStream& stream, std::string& buffer, std::string& line, std::int64_t deadline_ns, std::string& error, bool& unanswered) {
    std::uint8_t chunk[4096];
    while (buffer.find('\n') == std::string::npos) {
        if (buffer.size() > kMaxReplyLine) { error = "the target's answer is over 64 KiB"; return false; }
        const std::int64_t left_ms = (deadline_ns - platform::monotonic_ns()) / 1'000'000;
        if (left_ms <= 0 || !stream.wait_readable(static_cast<int>(left_ms))) { error = "no answer"; unanswered = true; return false; }
        const std::ptrdiff_t n = stream.recv_some(chunk);
        if (n <= 0) { error = "the target closed the connection"; return false; }
        buffer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
    }
    const std::size_t nl = buffer.find('\n');
    line = buffer.substr(0, nl);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    buffer.erase(0, nl + 1);
    return true;
}

bool parse_object(std::string_view text, Value& v) {
    core::json::ParseError perr;
    return core::json::parse(text, v, perr) && v.type() == core::json::Type::Object;
}

std::string refusal_of(const Value& v) {
    const std::string why = string_of(v, "error");
    return "the target refused: " + (why.empty() ? std::string("no reason") : why);
}

std::string project_name(std::string_view project) { return std::string(platform::file_name(platform::normalize(project))); }
}  // namespace

bool read_discovery(std::string_view file, Discovery& out, std::string& error) {
    out = Discovery{};
    out.file = std::string(file);
    if (!platform::exists(file) && !platform::is_link(file)) { error = std::string(file) + " does not exist"; return false; }
    std::vector<std::uint8_t> bytes;
    // checked on the descriptor it is read from: a file swapped in after a check by path is never read
    if (!platform::read_owner_only_bounded(file, kMaxDiscoveryBytes, bytes)) { error = std::string(file) + " " + std::string(kNotOwnerOnly) + " (or over 64 KiB)"; return false; }
    Value v;
    if (!parse_object(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v)) { error = std::string(file) + " is not a discovery file"; return false; }
    const Value* pid = v.find("pid");
    const Value* port = v.find("port");
    out.token = string_of(v, "token");
    out.address = string_of(v, "address");
    out.protocol = string_of(v, "protocol");
    out.project = string_of(v, "project");
    out.started_utc = string_of(v, "started_utc");
    out.program = string_of(v, "program");
    if (pid == nullptr || pid->type() != core::json::Type::Int || pid->as_int() <= 0 || pid->as_int() > kMaxPid || port == nullptr || port->type() != core::json::Type::Int ||
        port->as_int() <= 0 || port->as_int() > 65535 || out.token.empty() || !parse_kind(string_of(v, "kind"), out.kind)) {
        error = std::string(file) + " is not a discovery file";
        return false;
    }
    if (out.address != "127.0.0.1") { error = std::string(file) + " names an address other than 127.0.0.1"; return false; }
    out.pid = static_cast<std::uint32_t>(pid->as_int());
    out.port = static_cast<std::uint16_t>(port->as_int());
    return true;
}

bool attach_to(const Discovery& d, Attached& out, std::string& error, int timeout_ms) {
    const std::string where = "the target on 127.0.0.1:" + std::to_string(d.port);
    if (!platform::net_init()) { error = "no network stack"; return false; }
    std::string nonce;
    if (!make_nonce(nonce)) { error = "no secure random source"; return false; }
    if (!out.stream.connect(d.address, d.port, timeout_ms)) { error = where + " does not answer"; return false; }
    out.stream.set_timeout(timeout_ms);
    const auto deadline = [timeout_ms] { return platform::monotonic_ns() + std::int64_t{timeout_ms} * 1'000'000; };
    Object first;
    first.emplace_back("challenge", Value(nonce));
    Object protocol;
    protocol.emplace_back("major", Value(kProtocolMajor));
    protocol.emplace_back("minor", Value(kProtocolMinor));
    first.emplace_back("protocol", Value(std::move(protocol)));
    if (!out.stream.send_all(core::json::write_line(Value(std::move(first))))) { error = where + " closed the connection"; return false; }
    std::string buffer, line, why;
    Value v;
    if (!read_line(out.stream, buffer, line, deadline(), why, out.unanswered)) { error = where + ": " + why; return false; }
    if (!parse_object(line, v)) { error = where + " does not speak the debug protocol"; return false; }
    if (const Value* a = v.find("attached"); a != nullptr && a->type() == core::json::Type::Bool && !a->as_bool()) { error = refusal_of(v); return false; }
    const std::string target_nonce = string_of(v, "challenge");
    // nothing that depends on the token leaves this side before the target has shown it holds it
    if (!is_nonce(target_nonce) || !token_matches(string_of(v, "proof"), target_proof(d.token, nonce, target_nonce))) {
        error = where + " did not prove the token: it is not the process " + d.file + " names";
        return false;
    }
    Object second;
    second.emplace_back("proof", Value(client_proof(d.token, nonce, target_nonce)));
    if (!out.stream.send_all(core::json::write_line(Value(std::move(second))))) { error = where + " closed the connection"; return false; }
    if (!read_line(out.stream, buffer, line, deadline(), why, out.unanswered)) { error = where + ": " + why; return false; }
    const Value* attached = parse_object(line, v) ? v.find("attached") : nullptr;
    if (attached == nullptr || attached->type() != core::json::Type::Bool || !attached->as_bool()) { error = attached == nullptr ? where + " does not speak the debug protocol" : refusal_of(v); return false; }
    const Value* hello = v.find("hello");
    if (hello == nullptr || !parse_hello(*hello, out.hello)) { error = where + " sent no hello"; return false; }
    if (out.hello.major != kProtocolMajor) { error = "the target speaks protocol " + protocol_text(out.hello.major, out.hello.minor) + " against " + protocol_text(kProtocolMajor, kProtocolMinor); return false; }
    if (out.hello.pid != d.pid) { error = "the hello names pid " + std::to_string(out.hello.pid) + ", the file pid " + std::to_string(d.pid); return false; }
    out.rest = std::move(buffer);
    return true;
}

bool list_targets(std::string_view directory, std::vector<Target>& out, std::string& error, bool connect_own_process) {
    out.clear();
    const std::string dir = platform::normalize(directory);
    if (!platform::exists(dir) && !platform::is_link(dir)) return true;
    if (!platform::is_directory(dir) || !platform::is_owner_only(dir)) { error = dir + " " + std::string(kNotOwnerOnly); return false; }
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot list " + dir; return false; }
    const std::uint32_t self = platform::current_process_id();
    for (const platform::FileInfo& e : entries) {
        Target t;
        if (e.directory || !pid_of_name(e.name, t.pid)) continue;
        t.file = platform::join(dir, e.name);
        std::string why;
        if (!platform::is_owner_only(t.file)) {
            t.problem = "the file " + std::string(kNotOwnerOnly);
        } else if (!read_discovery(t.file, t.discovery, why)) {
            t.problem = why;
        } else if (t.discovery.pid != t.pid) {
            t.problem = "the file names pid " + std::to_string(t.discovery.pid);
        } else if (!platform::process_alive(t.pid) || (t.pid == self && !connect_own_process && !written_here(t.file))) {
            // only a discovery file of its own pid is removed, never another file of the directory
            (void)platform::remove_file(t.file);
            t.problem = "the process is gone; its file was removed";
        } else if (t.pid == self && !connect_own_process) {
            t.answered = true;
            t.hello = local_hello(t.discovery.kind, t.discovery.project, "");
        } else {
            Attached a;
            if (attach_to(t.discovery, a, why)) {
                t.answered = true;
                t.hello = std::move(a.hello);
            } else {
                t.problem = why;
                t.unanswered = a.unanswered;
            }
        }
        out.push_back(std::move(t));
    }
    std::sort(out.begin(), out.end(), [](const Target& a, const Target& b) { return a.pid < b.pid; });
    return true;
}

bool resolve_target(std::string_view spec, std::string_view directory, Discovery& out, std::string& error) {
    if (spec.empty()) { error = "no target named"; return false; }
    if (all_digits(spec)) {
        std::uint32_t pid = 0;
        if (!pid_of_name(std::string(spec) + ".json", pid)) { error = std::string(spec) + " is no pid"; return false; }
        const std::string file = platform::join(platform::normalize(directory), std::string(spec) + ".json");
        if (!platform::exists(file) && !platform::is_link(file)) { error = "no debug target with pid " + std::string(spec) + " in " + platform::normalize(directory); return false; }
        if (const std::string dir = platform::normalize(directory); !platform::is_directory(dir) || !platform::is_owner_only(dir)) { error = dir + " " + std::string(kNotOwnerOnly); return false; }
        if (!read_discovery(file, out, error)) return false;
        if (out.pid != pid) { error = file + " names pid " + std::to_string(out.pid); return false; }
        return true;
    }
    if (spec.find('/') != std::string_view::npos || spec.find('\\') != std::string_view::npos || spec.ends_with(".json")) return read_discovery(spec, out, error);
    std::vector<Target> targets;
    if (!list_targets(directory, targets, error)) return false;
    std::vector<const Target*> named;
    for (const Target& t : targets)
        if (t.problem.empty() && t.answered && (kind_name(t.hello.kind) == spec || project_name(t.hello.project) == spec)) named.push_back(&t);
    // a busy target has no hello yet: its owner-only file names it, and the attach still asks for the token
    if (named.empty())
        for (const Target& t : targets)
            if (t.unanswered && (kind_name(t.discovery.kind) == spec || project_name(t.discovery.project) == spec)) named.push_back(&t);
    if (named.empty()) { error = "no live debug target named " + std::string(spec) + " (its kind or its project folder's name)"; return false; }
    if (named.size() > 1) {
        error = std::string(spec) + " names " + std::to_string(named.size()) + " targets, pids";
        for (const Target* t : named) error += " " + std::to_string(t->pid);
        error += ": give the pid";
        return false;
    }
    out = named.front()->discovery;
    return true;
}

Value targets_json(std::span<const Target> targets) {
    Array list;
    for (const Target& t : targets) {
        Object o;
        o.emplace_back("pid", Value(static_cast<std::int64_t>(t.pid)));
        const bool read = t.discovery.pid != 0;
        o.emplace_back("kind", Value(std::string(t.answered ? kind_name(t.hello.kind) : read ? kind_name(t.discovery.kind) : std::string_view())));
        o.emplace_back("project", Value(t.answered ? t.hello.project : t.discovery.project));
        o.emplace_back("scene", Value(t.hello.scene));
        o.emplace_back("protocol", Value(t.answered ? protocol_text(t.hello.major, t.hello.minor) : t.discovery.protocol));
        o.emplace_back("engine", Value(t.hello.engine));
        o.emplace_back("commit", Value(t.hello.commit));
        o.emplace_back("build", Value(t.hello.build));
        o.emplace_back("profile", Value(t.hello.profile));
        o.emplace_back("schema", Value(t.hello.schema));
        o.emplace_back("address", Value(read ? t.discovery.address + ":" + std::to_string(t.discovery.port) : std::string()));
        o.emplace_back("started_utc", Value(t.discovery.started_utc));
        o.emplace_back("program", Value(t.discovery.program));
        o.emplace_back("file", Value(t.file));
        if (!t.problem.empty()) o.emplace_back("problem", Value(t.problem));
        list.emplace_back(Value(std::move(o)));
    }
    Object root;
    root.emplace_back("targets", Value(std::move(list)));
    return Value(std::move(root));
}

std::string targets_text(std::span<const Target> targets) {
    std::string out;
    for (const Target& t : targets) {
        out += std::to_string(t.pid);
        if (!t.problem.empty()) {
            out += "  problem: " + t.problem + "\n";
            continue;
        }
        out += "  " + std::string(kind_name(t.hello.kind)) + "  protocol " + protocol_text(t.hello.major, t.hello.minor) + "  " + t.discovery.address + ":" + std::to_string(t.discovery.port);
        out += "  engine " + t.hello.engine + "  project " + (t.hello.project.empty() ? std::string("-") : t.hello.project) + "  scene " + (t.hello.scene.empty() ? std::string("-") : t.hello.scene) + "\n";
    }
    return out;
}

}  // namespace jage::debug
