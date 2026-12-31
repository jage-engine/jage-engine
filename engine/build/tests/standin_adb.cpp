// Stand-in adb of the device tests: replays tools/android/adb_transcript.json in the scenario JAGE_STANDIN_ADB_SCENARIO, each call appended to JAGE_STANDIN_ADB_CALLS.
// With JAGE_STANDIN_ADB_SERVER=<folder> a call first starts a detached server unless one runs, its process id in <folder>/clients; it answers host:version on ANDROID_ADB_SERVER_PORT.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#include "jage/platform/entry.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

std::string env(const char* name) {
    std::string v;
    return p::get_env(name, v) ? v : std::string();
}

bool matches(const j::Value& a, std::string_view serial, const std::vector<std::string>& args) {
    if (const j::Value* s = a.find("serial"); s != nullptr && s->type() == j::Type::String && !s->as_string().empty() && s->as_string() != serial) return false;
    const j::Value* want = a.find("args");
    const std::size_t n = want != nullptr && want->type() == j::Type::Array ? want->as_array().size() : 0;
    const j::Value* more = a.find("more");
    if (args.size() < n || (args.size() > n && (more == nullptr || !more->as_bool()))) return false;
    for (std::size_t i = 0; i < n; ++i) {
        const std::string& w = want->as_array()[i].as_string();
        if (w.ends_with('*') ? !args[i].starts_with(std::string_view(w).substr(0, w.size() - 1)) : args[i] != w) return false;
    }
    return true;
}

const j::Value* answer(const j::Value& scenarios, const std::string& name, std::string_view serial, const std::vector<std::string>& args) {
    for (const j::Value* s = scenarios.find(name); s != nullptr;) {
        if (const j::Value* list = s->find("answers"); list != nullptr && list->type() == j::Type::Array)
            for (const j::Value& a : list->as_array()) if (matches(a, serial, args)) return &a;
        const j::Value* base = s->find("base");
        s = base != nullptr && base->type() == j::Type::String ? scenarios.find(base->as_string()) : nullptr;
    }
    return nullptr;
}

void append(const std::string& file, const std::string& line) {
    p::AppendFile f;
    if (f.open(file)) (void)f.write(line + "\n");
}

// the pid of the server of `folder` while it runs, 0 otherwise
std::uint32_t server_pid(const std::string& folder) {
    std::string text;
    if (!p::read_text(p::join(folder, "server.pid"), text) || !text.ends_with('\n')) return 0;
    const auto pid = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    return pid != 0 && p::process_alive(pid) ? pid : 0;
}

// adb's server: outlives the call that started it, ends when <folder>/stop appears or after 120 s
int serve(const std::string& folder) {
    p::TcpListener port;
    if (const std::string number = env("ANDROID_ADB_SERVER_PORT"); !number.empty() && (!p::net_init() || !port.listen("127.0.0.1", static_cast<std::uint16_t>(std::strtoul(number.c_str(), nullptr, 10))))) return 1;
    if (!p::write_text(p::join(folder, "server.pid"), std::to_string(p::current_process_id()) + "\n")) return 1;
    for (int i = 0; i < 2400 && !p::exists(p::join(folder, "stop")); ++i) {
        p::TcpStream client;
        if (port.port() == 0) { p::sleep_ns(50'000'000); continue; }
        if (!port.accept(client, 50)) continue;
        client.set_timeout(1000);
        std::string request;
        std::uint8_t bytes[64];
        for (std::ptrdiff_t n = 0; request.size() < 16 && (n = client.recv_some(bytes)) > 0;) request.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(n));
        if (request == "000chost:version") (void)client.send_all("OKAY00040029");
    }
    return 0;
}

// a call finds the server or starts it, and says so on stderr as adb does
bool ensure_server(const std::string& folder) {
    if (server_pid(folder) != 0) return true;
    (void)p::remove_file(p::join(folder, "stop"));
    const std::string_view args[] = {"standin-server", folder};
    if (p::launch_detached(p::ProgramClass::Engine, p::executable_path(), args) == 0) return false;
    for (int i = 0; i < 250 && server_pid(folder) == 0; ++i) p::sleep_ns(20'000'000);
    if (server_pid(folder) == 0) return false;
    append(p::join(folder, "starts"), "started");
    std::fprintf(stderr, "* daemon not running; starting now at tcp:5037\n* daemon started successfully\n");
    std::fflush(stderr);
    return true;
}

void lines(const j::Value& a, const char* key, std::FILE* to) {
    if (const j::Value* list = a.find(key); list != nullptr && list->type() == j::Type::Array)
        for (const j::Value& l : list->as_array()) std::fprintf(to, "%s\n", l.as_string().c_str());
    std::fflush(to);
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
#if defined(_WIN32)
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() == 2 && args[0] == "standin-server") return serve(args[1]);
    std::string line;
    for (const std::string& a : args) line += (line.empty() ? "" : " ") + a;
    if (const std::string calls = env("JAGE_STANDIN_ADB_CALLS"); !calls.empty()) {
        p::AppendFile log;
        if (log.open(calls)) (void)log.write(line + "\n");
    }
    if (args.size() == 1 && args[0] == "version") {
        std::printf("Android Debug Bridge version 1.0.41\nVersion 36.0.0-standin\n");
        return 0;
    }
    if (args.size() == 1 && args[0] == "kill-server") {
        if (const std::string server = env("JAGE_STANDIN_ADB_SERVER"); !server.empty() && server_pid(server) != 0) {
            (void)p::write_text(p::join(server, "stop"), "stop");
            for (int i = 0; i < 200 && server_pid(server) != 0; ++i) p::sleep_ns(50'000'000);
        }
        return 0;
    }
    if (const std::string server = env("JAGE_STANDIN_ADB_SERVER"); !server.empty()) {
        append(p::join(server, "clients"), std::to_string(p::current_process_id()));
        if (!ensure_server(server)) {
            std::fprintf(stderr, "standin adb: the server did not start\n");
            return 9;
        }
    }
    std::string serial;
    if (args.size() > 1 && args[0] == "-s") {
        serial = args[1];
        args.erase(args.begin(), args.begin() + 2);
    }
    std::string text;
    j::Value doc;
    j::ParseError perr;
    if (!p::read_text(env("JAGE_STANDIN_ADB_TRANSCRIPT"), text) || !j::parse(text, doc, perr) || doc.find("scenarios") == nullptr) {
        std::fprintf(stderr, "standin adb: no transcript in JAGE_STANDIN_ADB_TRANSCRIPT\n");
        return 9;
    }
    const std::string scenario = env("JAGE_STANDIN_ADB_SCENARIO");
    const j::Value* a = answer(*doc.find("scenarios"), scenario.empty() ? "smoke" : scenario, serial, args);
    if (a == nullptr) {
        std::fprintf(stderr, "standin adb: the scenario %s answers no call %s\n", scenario.empty() ? "smoke" : scenario.c_str(), line.c_str());
        return 9;
    }
    if (const j::Value* hang = a->find("hang"); hang != nullptr && hang->is_number()) p::sleep_ns(static_cast<std::int64_t>(hang->as_double() * 1e9));
    if (const j::Value* parts = a->find("bytes"); parts != nullptr && parts->type() == j::Type::Array)
        for (const j::Value& part : parts->as_array()) {
            const std::string& hex = part.find("hex")->as_string();
            std::string bytes;
            const auto nibble = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
            for (std::size_t i = 0; i + 1 < hex.size(); i += 2) bytes.push_back(static_cast<char>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
            const j::Value* repeat = part.find("repeat");
            for (std::int64_t n = repeat != nullptr ? repeat->as_int() : 1; n > 0; --n) std::fwrite(bytes.data(), 1, bytes.size(), stdout);
        }
    lines(*a, "stdout", stdout);
    lines(*a, "stderr", stderr);
    const j::Value* code = a->find("exit");
    return code != nullptr && code->is_number() ? static_cast<int>(code->as_int()) : 0;
}
