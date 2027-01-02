// Android devices through adb: the list with the rules of the engine's minimum API and the project's ABIs, and --install and --launch of a built APK (manual 28, "Devices and Build & Run").
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::android {
namespace {

using core::json::Value;

constexpr std::string_view kMarker = "jage_android_main returned";
constexpr std::string_view kNotAsked = "it was not asked for its Android version and ABIs: --device or ANDROID_SERIAL names the device to ask";

std::string adb_file() { return host_platform() == "windows" ? "adb.exe" : "adb"; }

bool is_file(const std::string& path) { return platform::exists(path) && !platform::is_directory(path); }

std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    return std::string(s);
}

std::vector<std::string> split(std::string_view text, char by) {
    std::vector<std::string> out;
    while (!text.empty()) {
        const std::size_t at = text.find(by);
        std::string part = trimmed(text.substr(0, at));
        if (!part.empty()) out.push_back(std::move(part));
        if (at == std::string_view::npos) break;
        text.remove_prefix(at + 1);
    }
    return out;
}

std::string joined(std::span<const std::string> words, std::string_view by) {
    std::string out;
    for (const std::string& w : words) out += (out.empty() ? "" : std::string(by)) + w;
    return out;
}

// a key:value field of adb devices -l: a lowercase key, a colon, a value
bool field(std::string_view token, std::string_view& key, std::string_view& value) {
    const std::size_t colon = token.find(':');
    if (colon == 0 || colon == std::string_view::npos || colon + 1 >= token.size()) return false;
    for (const char c : token.substr(0, colon)) if (!(c == '_' || (c >= 'a' && c <= 'z'))) return false;
    key = token.substr(0, colon);
    value = token.substr(colon + 1);
    return true;
}

std::string spaced(std::string text) {
    std::replace(text.begin(), text.end(), '_', ' ');
    return text;
}

std::string shell_quote(std::string_view text) {
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// `-v tag` writes "I/jage    : <message>", the tag padded to eight characters
std::string message_of(std::string_view line) {
    const std::size_t sep = line.find(": ");
    if (sep != std::string_view::npos && line.substr(0, sep).find('/') != std::string_view::npos) return std::string(line.substr(sep + 2));
    return std::string(line);
}

// logcat's own lines between the app's: "--------- beginning of main"
bool logcat_note(std::string_view line) { return line.starts_with("---------"); }

// a device's text on one printable line: a control character is a space
std::string one_line(std::string_view text) {
    std::string out;
    for (const char c : trimmed(text)) out += static_cast<unsigned char>(c) < 0x20 || c == 0x7f ? ' ' : c;
    return out;
}

// the first line of the output that starts with `word`
bool line_starts(std::string_view text, std::string_view word, std::string& line) {
    for (const std::string& l : split(text, '\n'))
        if (l.starts_with(word)) { line = l; return true; }
    return false;
}

// adb install's "Failure [<reason>]": a line of its own, or the end of adb's "adb: failed to install <apk>: Failure [...]"
bool install_failure(std::string_view text, std::string& failure) {
    constexpr std::string_view kFailure = "Failure [", kFailed = "adb: failed to install ";
    for (const std::string& l : split(text, '\n')) {
        const std::size_t at = l.starts_with(kFailed) ? l.rfind(": " + std::string(kFailure)) : std::string::npos;
        if (l.starts_with(kFailure) || at != std::string::npos) { failure = at != std::string::npos ? l.substr(at + 2) : l; return true; }
    }
    return false;
}

// every adb call stays in the caller's process tree, so a cancel ends it; the server adb starts leaves that tree by itself
ToolOptions adb_call(const std::atomic<bool>* stop = nullptr) {
    ToolOptions o;
    o.client = true;
    o.stop = stop;
    return o;
}

// adb's server started on its own before the first call, so it leaves the jobs of an operation that allow it (Windows) and outlives it
bool start_server(const std::string& adb, int seconds, const std::atomic<bool>* stop, std::string& error) {
    ToolOptions o = adb_call(stop);
    o.server_start = true;
    ToolRun r;
    const std::vector<std::string> args{"start-server"};
    if (!run_tool(platform::ProgramClass::Toolchain, adb, args, seconds, r, error, o)) return false;
    if (r.exit_code != 0) { error = command_line(adb, args) + " failed (exit code " + std::to_string(r.exit_code) + "): " + last_line(r.output); return false; }
    return true;
}

// whether a server of this adb's version answers on adb's port: a client of another version ends that server and starts its own
bool server_answers(const std::string& adb, const DeviceQuery& query) {
    std::string value, host = "127.0.0.1";
    if (platform::get_env("ADB_SERVER_SOCKET", value) && !value.empty()) return false;
    if (platform::get_env("ANDROID_ADB_SERVER_ADDRESS", value) && !value.empty()) host = value;
    const int port = platform::get_env("ANDROID_ADB_SERVER_PORT", value) && !value.empty() ? std::atoi(value.c_str()) : 5037;
    platform::TcpStream server;
    if (port <= 0 || port > 65535 || !platform::net_init() || !server.connect(host, static_cast<std::uint16_t>(port), 500)) return false;
    server.set_timeout(1000);
    if (!server.send_all("000chost:version")) return false;
    std::string answer;
    std::uint8_t bytes[64];
    for (std::ptrdiff_t n = 0; answer.size() < 12 && (n = server.recv_some(bytes)) > 0;) answer.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(n));
    if (answer.size() < 12 || !answer.starts_with("OKAY0004")) return false;
    // "Android Debug Bridge version 1.0.41": its last number is what host:version answers in hex
    ToolRun r;
    std::string error;
    const std::vector<std::string> args{"version"};
    if (!run_tool(platform::ProgramClass::Toolchain, adb, args, query.list_seconds, r, error, adb_call(query.stop)) || r.exit_code != 0) return false;
    const std::string first = trimmed(std::string_view(r.stdout_text).substr(0, r.stdout_text.find('\n')));
    return std::strtol(answer.substr(8, 4).c_str(), nullptr, 16) == std::strtol(first.substr(first.rfind('.') + 1).c_str(), nullptr, 10);
}

bool exit_code_of(std::string_view message, int& code) {
    const std::size_t at = message.find(kMarker);
    if (at == std::string_view::npos) return false;
    const std::string tail = trimmed(message.substr(at + kMarker.size()));
    char* end = nullptr;
    const long v = std::strtol(tail.c_str(), &end, 10);
    code = end != tail.c_str() && *end == '\0' ? static_cast<int>(v) : 1;
    return true;
}

}  // namespace

bool find_adb(std::string_view sdk_option, std::string_view home_of_tools, Adb& out, std::string& error) {
    out = Adb{};
    const std::string file = adb_file();
    if (!sdk_option.empty()) {
        const std::string path = platform::join(platform::join(std::string(sdk_option), "platform-tools"), file);
        if (!is_file(path)) { error = "the Android SDK of --sdk has no " + path + ": install its platform-tools, or leave --sdk out for JAGE's own adb"; return false; }
        out = Adb{path, std::string(kFromOption)};
        return true;
    }
    // the person's own SDK, whose server their other tools share; without an adb there the module's is no silent stand-in
    if (std::string sdk; platform::get_env("ANDROID_HOME", sdk) && !sdk.empty()) {
        const std::string path = platform::join(platform::join(sdk, "platform-tools"), file);
        if (platform::is_absolute(sdk)) platform::admit_engine_reads(sdk);  // the starter's
        if (!is_file(path)) {
            error = "ANDROID_HOME names an Android SDK without " + path + ": install its platform-tools, or unset ANDROID_HOME for JAGE's own adb (jage engine module install android --part platform-tools)";
            return false;
        }
        out = Adb{path, std::string(kFromEnvironment)};
        return true;
    }
    std::string broken;
    if (const ToolPart* part = tool_part("platform-tools"); part != nullptr && !home_of_tools.empty()) {
        std::string why;
        if (quick_check_part(home_of_tools, *part, why)) {
            out = Adb{platform::join(tool_part_root(home_of_tools, *part, tool_host()), file), std::string(kFromModule)};
            return true;
        }
        ToolPartRecord r;
        std::string ignored;
        if (read_tool_part(tool_part_folder(home_of_tools, *part), r, ignored) != ToolPartState::Missing)
            broken = "; JAGE's own platform-tools part does not verify (" + why + "): jage engine module verify android names its repair";
    }
    error = "no adb to list Android devices: install JAGE's own with jage engine module install android --part platform-tools, or set ANDROID_HOME to an Android SDK with its platform-tools" + broken;
    return false;
}

std::vector<AdbLine> parse_adb_devices(std::string_view text) {
    std::vector<AdbLine> out;
    for (const std::string& line : split(text, '\n')) {
        // the header and the server's own notes ("* daemon started successfully")
        if (line.starts_with("List of devices") || line.starts_with("*") || line.starts_with("adb ")) continue;
        std::vector<std::string> tokens;
        // adb's serial of a device that reports none is three words
        constexpr std::string_view kNoSerial = "(no serial number)";
        std::size_t first = 0;
        if (line.starts_with(kNoSerial)) {
            tokens.emplace_back(kNoSerial);
            first = kNoSerial.size();
        }
        for (std::size_t at = first; at < line.size();) {
            const std::size_t start = line.find_first_not_of(" \t", at);
            if (start == std::string::npos) break;
            const std::size_t end = std::min(line.find_first_of(" \t", start), line.size());
            tokens.push_back(line.substr(start, end - start));
            at = end;
        }
        if (tokens.size() < 2) continue;
        AdbLine l;
        l.serial = tokens[0];
        std::size_t i = 1;
        std::string state;
        for (std::string_view key, value; i < tokens.size() && !field(tokens[i], key, value); ++i) state += (state.empty() ? "" : " ") + tokens[i];
        for (std::string_view key, value; i < tokens.size(); ++i) {
            if (!field(tokens[i], key, value)) continue;
            if (key == "model") l.model = std::string(value);
            else if (key == "device") l.device = std::string(value);
            else if (key == "transport_id") l.transport = std::string(value);
        }
        // "no permissions (<adb's sentence>); see [<url>]": the state is its first two words, the sentence its detail
        if (state.starts_with("no permissions")) {
            l.detail = trimmed(std::string_view(state).substr(14));
            state = "no permissions";
        }
        l.state = state;
        out.push_back(std::move(l));
    }
    return out;
}

bool device_takes(int api_level, std::span<const std::string> device_abis, std::span<const std::string> project_abis, std::string& why) {
    why.clear();
    if (api_level < kMinSdk) {
        why = "it runs Android API " + std::to_string(api_level) + ", below this engine's minimum, API " + std::to_string(kMinSdk);
        return false;
    }
    for (const std::string& abi : device_abis)
        if (std::find(project_abis.begin(), project_abis.end(), abi) != project_abis.end()) return true;
    why = "it runs " + (device_abis.empty() ? std::string("no ABI it names") : joined(device_abis, ", ")) + ", and the project builds " + joined(project_abis, ", ") + " (player.android_abis)";
    return false;
}

std::string state_sentence(const AdbLine& line) {
    if (line.state == "unauthorized") return "unlock the device and allow USB debugging for this computer";
    if (line.state == "offline") return "reconnect the cable";
    if (line.state == "no permissions") return "adb may not open the device: " + (line.detail.empty() ? std::string("its udev rules let this user in") : line.detail);
    return "the device is " + (line.state.empty() ? std::string("in no state adb names") : line.state) + "; a build installs only on a device adb lists as device";
}

std::vector<std::string> project_abis(std::string_view project) {
    std::vector<std::string> abis;
    std::string text;
    core::json::Value doc;
    core::json::ParseError perr;
    if (!project.empty() && platform::read_text(platform::join(std::string(project), "project.json"), text) && core::json::parse(text, doc, perr)) {
        const Value* settings = doc.find("settings");
        const Value* player = settings != nullptr && settings->type() == core::json::Type::Object ? settings->find("player") : nullptr;
        const Value* list = player != nullptr && player->type() == core::json::Type::Object ? player->find("android_abis") : nullptr;
        if (list != nullptr && list->type() == core::json::Type::Array)
            for (const Value& v : list->as_array()) if (v.type() == core::json::Type::String) abis.push_back(v.as_string());
    }
    if (abis.empty()) for (const std::string_view a : kAbis) abis.emplace_back(a);
    return abis;
}

namespace {

// asks one device in the state `device` for three properties, each with its own limit; a device that does not answer is not usable
bool read_device(const DeviceQuery& query, const std::string& adb, Device& d, std::string& error) {
    std::string props[3];
    std::string why;
    const char* names[3] = {"ro.product.model", "ro.build.version.sdk", "ro.product.cpu.abilist"};
    for (int i = 0; i < 3 && why.empty(); ++i) {
        ToolRun p;
        std::string read_error;
        const std::vector<std::string> get{"-s", d.id, "shell", "getprop", names[i]};
        if (!run_tool(platform::ProgramClass::Toolchain, adb, get, query.read_seconds, p, read_error, adb_call(query.stop))) why = read_error;
        else if (p.exit_code != 0) why = command_line(adb, get) + " failed (exit code " + std::to_string(p.exit_code) + "): " + last_line(p.output);
        else props[i] = trimmed(p.stdout_text);
    }
    if (query.stop != nullptr && query.stop->load(std::memory_order_acquire)) { error = "the device list was stopped"; return false; }
    if (!one_line(props[0]).empty()) d.name = one_line(props[0]);
    const std::vector<std::string> device_abis = split(props[2], ',');
    char* end = nullptr;
    const long api = std::strtol(props[1].c_str(), &end, 10);
    if (why.empty() && (props[1].empty() || *end != '\0')) why = "the device names no API level (ro.build.version.sdk: " + (props[1].empty() ? std::string("empty") : props[1]) + ")";
    d.asked = true;
    if (why.empty()) {
        d.os = "Android API " + std::to_string(api);
        d.usable = device_takes(static_cast<int>(api), device_abis, project_abis(query.project), why);
    }
    d.why = d.usable ? std::string() : why;
    if (!device_abis.empty()) d.detail = "ABIs " + joined(device_abis, ", ") + (d.detail.empty() ? "" : "; ") + d.detail;
    return true;
}

}  // namespace

bool list_devices(const DeviceQuery& query, DeviceList& out, std::string& error) {
    out = DeviceList{};
    Adb adb;
    if (!find_adb(query.sdk, tool_home(), adb, error)) return false;
    out.tool = adb.path;
    if (query.device.empty()) (void)platform::get_env("ANDROID_SERIAL", out.named);
    if (query.running_only) {
        if (!server_answers(adb.path, query)) { out.idle = true; return true; }
    } else if (!start_server(adb.path, query.list_seconds, query.stop, error)) {
        return false;
    }
    ToolRun r;
    const std::vector<std::string> args{"devices", "-l"};
    if (!run_tool(platform::ProgramClass::Toolchain, adb.path, args, query.list_seconds, r, error, adb_call(query.stop))) return false;
    if (r.exit_code != 0) { error = command_line(adb.path, args) + " failed (exit code " + std::to_string(r.exit_code) + "): " + last_line(r.output); return false; }
    for (const AdbLine& line : parse_adb_devices(r.stdout_text)) {
        Device d;
        d.id = line.serial;
        d.state = line.state;
        d.model = one_line(line.model);
        d.name = line.model.empty() ? line.serial : one_line(spaced(line.model));
        d.ready = line.state == "device";
        if (!d.ready) {
            d.why = state_sentence(line);
            d.detail = line.detail;
        } else {
            d.why = std::string(kNotAsked);
            if (!line.device.empty()) d.detail = "device " + line.device;
            if (!line.transport.empty()) d.detail += (d.detail.empty() ? "" : "; ") + std::string("transport ") + line.transport;
        }
        out.devices.push_back(std::move(d));
    }
    const std::vector<std::size_t> hits = named_devices(out, query.device.empty() ? out.named : query.device);
    return hits.size() != 1 || !out.devices[hits[0]].ready || read_device(query, adb.path, out.devices[hits[0]], error);
}

std::string start_command(std::string_view package, std::span<const std::string> arguments) {
    std::vector<std::string> words{"am", "start", "-S", "-W", "-n", std::string(package) + "/" + std::string(kActivity)};
    if (!arguments.empty()) {
        std::string value;
        for (const std::string& a : arguments) {
            std::string escaped;
            for (const char c : a) escaped += c == ',' ? std::string("\\,") : std::string(1, c);
            value += (value.empty() ? "" : ",") + escaped;
        }
        words.insert(words.end(), {"--esa", "jage.args", value});
    }
    std::string out;
    for (const std::string& w : words) out += (out.empty() ? "" : " ") + shell_quote(w);
    return out;
}

bool deploy(const Deploy& d, DeployReport& report, int& exit_code, std::string& error) {
    report = DeployReport{};
    exit_code = 0;
    const auto say = [&](const std::string& line) { if (d.echo) d.echo(line, false); };
    const auto adb = [&](std::vector<std::string> args) {
        args.insert(args.begin(), {"-s", d.serial});
        return args;
    };
    if (!start_server(d.adb, d.state_seconds, d.stop, error)) return false;
    ToolRun r;
    const std::vector<std::string> state = adb({"get-state"});
    if (!run_tool(platform::ProgramClass::Toolchain, d.adb, state, d.state_seconds, r, error, adb_call(d.stop))) return false;
    if (trimmed(r.stdout_text) != "device") {
        error = "the device " + (d.name.empty() ? d.serial : d.name + " (" + d.serial + ")") + " is not ready (adb get-state: " + (trimmed(r.output).empty() ? std::string("no answer") : last_line(r.output)) + ")";
        return false;
    }
    if (d.install || d.launch) {
        const std::vector<std::string> install = adb({"install", "-r", "-t", d.apk});
        if (!run_tool(platform::ProgramClass::Toolchain, d.adb, install, d.install_seconds, r, error, adb_call(d.stop))) return false;
        std::string failure;
        if (install_failure(r.output, failure) || r.exit_code != 0) {
            error = command_line(d.adb, install) + " failed: " + (failure.empty() ? last_line(r.output) : failure);
            // never acted on: the installed app's data goes with an uninstall
            if (failure.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos)
                error += "; the installed " + d.package + " is signed with another key: build with that key, or remove the installed app and its data before you run again: adb -s " + d.serial + " uninstall " + d.package;
            return false;
        }
        report.installed = true;
        say("installed " + d.apk + " as " + d.package + " on " + d.serial);
    }
    if (!d.launch) return true;
    // an old exit line left in the log would read as this run's
    const std::vector<std::string> clear = adb({"logcat", "-c"});
    if (!run_tool(platform::ProgramClass::Toolchain, d.adb, clear, d.clear_seconds, r, error, adb_call(d.stop))) return false;
    if (r.exit_code != 0) { error = command_line(d.adb, clear) + " failed (exit code " + std::to_string(r.exit_code) + "): " + last_line(r.output); return false; }
    say("starting " + d.package + "/" + std::string(kActivity) + (d.arguments.empty() ? std::string() : " with " + joined(d.arguments, " ")));
    const std::vector<std::string> start = adb({"shell", start_command(d.package, d.arguments)});
    if (!run_tool(platform::ProgramClass::Toolchain, d.adb, start, d.start_seconds, r, error, adb_call(d.stop))) return false;
    if (std::string line; line_starts(r.output, "Error", line) || r.exit_code != 0) {
        error = "adb -s " + d.serial + " shell am start failed: " + (line.empty() ? last_line(r.output) : line);
        return false;
    }
    report.launched = true;
    // the log of the tag jage until the exit line, each line as it comes
    std::string pending;
    int code = 0;
    ToolOptions o = adb_call(d.stop);
    o.stop_seconds = 0;
    o.keep = 64 * 1024;
    o.echo = [&](std::string_view chunk, const std::string&) {
        pending += chunk;
        for (std::size_t nl = pending.find('\n'); nl != std::string::npos && !report.exit_line; nl = pending.find('\n')) {
            const std::string line = trimmed(std::string_view(pending).substr(0, nl));
            pending.erase(0, nl + 1);
            if (logcat_note(line)) continue;
            const std::string message = message_of(line);
            if (d.echo) d.echo(message, true);
            report.exit_line = exit_code_of(message, code);
        }
        return report.exit_line;
    };
    const std::vector<std::string> log = adb({"logcat", "-v", "tag", "jage:V", "*:S"});
    std::string log_error;
    const bool ended = run_tool(platform::ProgramClass::Toolchain, d.adb, log, d.launch_seconds, r, log_error, o);
    if (report.exit_line) { exit_code = code; return true; }
    if (!ended && r.timed_out)
        error = "the app wrote no line \"" + std::string(kMarker) + " <code>\" within " + std::to_string(d.launch_seconds) + " s (--launch-timeout gives it more); it may still run: adb -s " + d.serial +
                " shell am force-stop " + d.package + " ends it";
    else if (!ended) error = log_error;
    else error = command_line(d.adb, log) + " ended (exit code " + std::to_string(r.exit_code) + ") before the app's line \"" + std::string(kMarker) + " <code>\": " + last_line(r.output);
    return false;
}

namespace {

std::string option_of(const BuildOptions& o, std::string_view name) {
    std::string value;
    for (const auto& [k, v] : o.exporter_options) if (k == name) value = v;
    return value;
}

std::string report_text(const BuildResult& r, std::string_view key) {
    for (const auto& [k, v] : r.report) if (k == key && v.type() == core::json::Type::String) return v.as_string();
    return {};
}

bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) {
    exit_code = 1;
    Deploy d;
    d.launch = !option_of(o, "launch").empty();
    d.install = d.launch || !option_of(o, "install").empty();
    d.apk = r.app;
    d.package = report_text(r, "android_package");
    d.arguments = o.run_arguments;
    if (const std::string t = option_of(o, "launch-timeout"); !t.empty()) d.launch_seconds = std::atoi(t.c_str());
    d.echo = [&o, json](std::string_view line, bool app) {
        if (o.launch_echo) { o.launch_echo(line, app); return; }
        std::FILE* to = json ? stderr : stdout;
        std::fprintf(to, "%.*s\n", static_cast<int>(line.size()), line.data());
        std::fflush(to);
    };
    // the device the build chose before it began, never a second choice: another one may have been plugged in since
    d.serial = r.device.id;
    d.name = r.device.name;
    DeployReport done;
    Adb adb;
    bool ok = find_adb(option_of(o, "sdk"), tool_home(), adb, error);
    if (ok && d.serial.empty()) { ok = false; error = "no device was chosen before the build"; }
    if (ok) {
        d.adb = adb.path;
        int code = 1;
        ok = deploy(d, done, code, error);
        if (ok) exit_code = code;
    }
    report = {{"device", Value(d.serial)}, {"device_name", Value(d.name)}, {"installed", Value(done.installed)}, {"launched", Value(done.launched)},
              {"exit_line", Value(done.exit_line)}, {"exit_code", ok ? Value(exit_code) : Value()}, {"error", Value(ok ? std::string() : error)}};
    return ok;
}

bool list(const DeviceQuery& query, DeviceList& out, std::string& error) { return list_devices(query, out, error); }
bool read(const DeviceQuery& query, const DeviceList& list, Device& device, std::string& error) { return read_device(query, list.tool, device, error); }

}  // namespace

JAGE_DEVICE_PLATFORM("android", &list, &launch, &read);

}  // namespace jage::build::android
