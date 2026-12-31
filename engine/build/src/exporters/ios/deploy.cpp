// --install and --launch of an iOS build: the simulator through simctl, a device through devicectl, a Catalyst app as a Mac process (manual 28, "iOS").
#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "ios_internal.hpp"
#include "jage/build/devices.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build::ios::detail {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kXcrun = "/usr/bin/xcrun";
constexpr int kListSeconds = 60, kBootSeconds = 180, kInstallSeconds = 300, kStopSeconds = 30;
constexpr std::size_t kTail = 64 * 1024;  // of the app's output: what the exit line and an error read

// What a person at the Mac does when the simulator's services answer no request.
std::string simulator_check(std::string_view udid) {
    const std::string id = udid.empty() ? std::string("<udid>") : std::string(udid);
    return "the simulator's app services answer no request: a launch that SpringBoard takes and never answers leaves every later app request to the device waiting (seen with a device booted from a session without the Mac's desktop); "
           "shut the device down and boot it again (xcrun simctl shutdown " + id + ", xcrun simctl boot " + id + "), show it in Xcode's DeviceHub on the Mac's desktop, then run the command again (manual 28, \"The simulator\")";
}
constexpr std::string_view kDeviceCheck = "the device is connected, unlocked, trusts this Mac and has Developer Mode on (manual 28, \"A device for the first time\")";

// complete lines of `pending` to the echo, the rest kept for the next chunk
void echo_lines(const Deploy& d, std::string& pending, bool app) {
    for (std::size_t nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n')) {
        std::string_view line = std::string_view(pending).substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        d.echo(line, app);
        pending.erase(0, nl + 1);
    }
}

// the step's own lines: to the build's echo, else on stdout, or on stderr when stdout carries the JSON document
void say(const Deploy& d, std::string_view text) {
    if (d.echo) {
        std::string pending(text);
        echo_lines(d, pending, false);
        if (!pending.empty()) d.echo(pending, false);
        return;
    }
    std::FILE* to = d.quiet ? stderr : stdout;
    std::fwrite(text.data(), 1, text.size(), to);
    std::fflush(to);
}

std::string nonce() {
    unsigned char bytes[16];
    if (sodium_init() < 0) return {};
    randombytes_buf(bytes, sizeof bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char b : bytes) { out.push_back(kHex[b >> 4]); out.push_back(kHex[b & 15]); }
    return out;
}

bool simulators(std::vector<SimDevice>& out, std::string& error) {
    const std::vector<std::string> args{"simctl", "list", "devices", "available", "-j"};
    ToolRun r;
    if (!run_tool(kXcrun, args, kListSeconds, simulator_check({}), r, error)) return false;
    if (r.exit_code != 0 || !parse_simulators(r.output, out)) {
        error = "xcrun simctl list devices available -j gave no device list (" + last_line(r.output) + "): install a simulator runtime (Xcode > Settings > Components)";
        return false;
    }
    return true;
}

// the chosen simulator booted, its app services answering
bool ready_simulator(const Deploy& d, const SimDevice& sim, std::string& error) {
    ToolRun r;
    // the device's app services answer, or the install and the launch would wait for them without end
    const std::vector<std::string> probe{"simctl", "listapps", sim.udid};
    if (sim.state == "Booted") return run_tool(kXcrun, probe, 30, simulator_check(sim.udid), r, error);
    say(d, "booting the simulator " + sim.name + " (" + sim.udid + ")\n");
    const std::vector<std::string> boot{"simctl", "boot", sim.udid};
    if (!run_tool(kXcrun, boot, kBootSeconds, simulator_check(sim.udid), r, error)) return false;
    if (r.exit_code != 0 && r.output.find("current state: Booted") == std::string::npos) { error = "xcrun simctl boot " + sim.udid + " failed: " + last_line(r.output); return false; }
    // the device's state from the list: simctl bootstatus can wait without end
    const std::int64_t until = platform::monotonic_ns() + static_cast<std::int64_t>(kBootSeconds) * 1'000'000'000;
    while (platform::monotonic_ns() < until) {
        std::vector<SimDevice> now;
        if (!simulators(now, error)) return false;
        for (const SimDevice& s : now) if (s.udid == sim.udid && s.state == "Booted") return run_tool(kXcrun, probe, 30, simulator_check(sim.udid), r, error);
        platform::sleep_ns(1'000'000'000);
    }
    error = "the simulator " + sim.udid + " did not report Booted within " + std::to_string(kBootSeconds) + " s; " + simulator_check(sim.udid);
    return false;
}

// The app's run: its output streamed through, its code from the exit line of this launch (or, Catalyst, its process); the app is stopped where it runs when the time is up.
bool run_app(const Deploy& d, std::string_view program, const std::vector<std::string>& args, const std::vector<std::string>& environment, std::string_view check, bool marker,
             const std::string& launch_nonce, const std::function<void()>& stop, DeployReport& report, int& exit_code, std::string& error) {
    ToolRun r;
    int code = 0;
    std::string pending;
    const bool ended = run_tool(program, args, d.launch_seconds, check, r, error, [&](std::string_view chunk, const std::string& tail) {
        if (d.echo) {
            pending += chunk;
            echo_lines(d, pending, true);
        } else say(d, chunk);
        return marker && exit_line(tail, launch_nonce, code);
    }, environment, kTail);
    if (d.echo && !pending.empty()) d.echo(pending, true);
    report.launched = true;
    int seen = 0;
    report.exit_line = exit_line(r.output, launch_nonce, seen);
    const bool returned = marker && exit_line(r.output, launch_nonce, code);
    if (!ended) {
        if (stop) stop();
        return false;
    }
    if (!marker) {
        exit_code = r.exit_code;
        if (r.exit_code < 0) { error = std::string(program) + " ended without an exit code (a signal ended it)"; return false; }
        return true;
    }
    if (!returned) {
        if (stop) stop();
        error = command_line(program, args) + " ended (exit code " + std::to_string(r.exit_code) + ") without this launch's exit line \"platform: jage_ios_main returned <code> (launch " + launch_nonce +
                ")\": the app did not start, crashed or was ended by the system; its crash report is in Xcode > Window > Devices and Simulators" + (r.exit_code != 0 ? ", the tool's last line: " + last_line(r.output) : std::string());
        return false;
    }
    exit_code = code;
    return true;
}

}  // namespace

std::vector<std::string> simctl_install_args(std::string_view udid, std::string_view app) { return {"simctl", "install", std::string(udid), safe_path(app)}; }

std::vector<std::string> simctl_launch_args(std::string_view udid, std::string_view bundle_id, std::span<const std::string> arguments) {
    // simctl takes its options before the device; what follows the bundle id is the app's argv
    std::vector<std::string> a{"simctl", "launch", "--console-pty", "--terminate-running-process", std::string(udid), std::string(bundle_id)};
    a.insert(a.end(), arguments.begin(), arguments.end());
    return a;
}

std::vector<std::string> devicectl_install_args(std::string_view device, std::string_view app) {
    return {"devicectl", "device", "install", "app", "--device=" + std::string(device), "--", safe_path(app)};
}

std::vector<std::string> devicectl_launch_args(std::string_view device, std::string_view bundle_id, std::span<const std::string> arguments) {
    // the first -- ends devicectl's own options: the bundle id and every argument after it go to the app as they are
    std::vector<std::string> a{"devicectl", "device", "process", "launch", "--console", "--terminate-existing", "--device=" + std::string(device), "--", std::string(bundle_id)};
    a.insert(a.end(), arguments.begin(), arguments.end());
    return a;
}

std::vector<std::string> launch_environment(Variant v, std::string_view launch_nonce) {
    const std::string_view prefix = v == Variant::Simulator ? "SIMCTL_CHILD_" : v == Variant::Device ? "DEVICECTL_CHILD_" : "";
    return {std::string(prefix) + "JAGE_LAUNCH_NONCE=" + std::string(launch_nonce)};
}

bool parse_simulators(std::string_view json, std::vector<SimDevice>& out) {
    out.clear();
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(json, v, perr) || v.find("devices") == nullptr || v.find("devices")->type() != Type::Object) return false;
    for (const auto& [runtime, list] : v.find("devices")->as_object()) {
        if (list.type() != Type::Array || runtime.find("iOS") == std::string::npos) continue;
        for (const Value& d : list.as_array()) {
            const auto str = [&](const char* k) { const Value* x = d.find(k); return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); };
            out.push_back(SimDevice{str("udid"), str("name"), str("state"), str("deviceTypeIdentifier"), runtime});
        }
    }
    return true;
}

bool runtime_meets_minimum(std::string_view runtime) noexcept {
    // the runtime's version follows "iOS-": 27-2 is 27.2; a major of 18 or more holds MinimumOSVersion 18.0
    const std::size_t at = runtime.rfind("iOS-");
    if (at == std::string_view::npos) return false;
    int major = 0, digits = 0;
    for (std::size_t i = at + 4; i < runtime.size() && runtime[i] >= '0' && runtime[i] <= '9' && digits < 4; ++i, ++digits) major = major * 10 + (runtime[i] - '0');
    return digits != 0 && major >= 18;
}

bool choose_simulator(const std::vector<SimDevice>& all, std::string_view wanted, SimDevice& out, std::string& error) {
    const SimDevice* pick = nullptr;
    for (const SimDevice& d : all)
        if (!wanted.empty() && (d.udid == wanted || d.name == wanted) && (pick == nullptr || d.state == "Booted")) pick = &d;
    if (!wanted.empty()) {
        if (pick == nullptr) {
            std::string names;
            for (const SimDevice& d : all) names += (names.empty() ? "" : ", ") + d.name + " (" + d.udid + ")";
            error = "--device " + std::string(wanted) + " is no available simulator: " + (names.empty() ? std::string("none is installed") : names);
            return false;
        }
        if (!runtime_meets_minimum(pick->runtime)) { error = "the simulator " + pick->name + " runs " + pick->runtime + ", older than the bundle's MinimumOSVersion " + std::string(kMinimumOs) + ": name one of an iOS 18 runtime or newer"; return false; }
        out = *pick;
        return true;
    }
    for (const SimDevice& d : all) if (pick == nullptr && d.state == "Booted" && runtime_meets_minimum(d.runtime)) pick = &d;
    for (const SimDevice& d : all) if (pick == nullptr && d.type.find("iPad") != std::string::npos && runtime_meets_minimum(d.runtime)) pick = &d;
    if (pick == nullptr) { error = "no iPad simulator of iOS 18 or newer is available: add one in Xcode > Window > Devices and Simulators, or name one with --device"; return false; }
    out = *pick;
    return true;
}

bool deploy(const Deploy& d, DeployReport& report, int& exit_code, std::string& error) {
    exit_code = 0;
    report = DeployReport{};
    report.nonce = nonce();
    if (report.nonce.empty()) { error = "no random source for the launch's nonce"; return false; }
    const std::vector<std::string> environment = launch_environment(d.variant, report.nonce);
    if (d.variant == Variant::Catalyst) {
        if (!d.launch) return true;
        report.device = "this Mac";
        say(d, "launching " + d.executable + " as a Mac Catalyst app\n");
        return run_app(d, safe_path(d.executable), d.arguments, environment, "the app runs in the Mac's desktop session; --launch-timeout gives it more time", false, report.nonce, {}, report, exit_code, error);
    }
    if (d.variant == Variant::Simulator) {
        std::vector<SimDevice> all;
        SimDevice sim;
        if (!simulators(all, error) || !choose_simulator(all, d.device, sim, error) || !ready_simulator(d, sim, error)) return false;
        report.device = sim.udid;
        report.device_name = sim.name;
        ToolRun r;
        if (d.install) {
            if (!run_tool(kXcrun, simctl_install_args(sim.udid, d.app), kInstallSeconds, simulator_check(sim.udid), r, error)) return false;
            if (r.exit_code != 0) { error = "xcrun simctl install " + sim.udid + " failed: " + last_line(r.output); return false; }
            report.installed = true;
            say(d, "installed " + d.bundle_id + " into the simulator " + sim.name + " (" + sim.udid + ")\n");
        }
        if (!d.launch) return true;
        say(d, "launching " + d.bundle_id + " in the simulator " + sim.name + "\n");
        // a run that is stopped leaves no app behind in the simulator
        const auto stop = [&] {
            ToolRun t;
            std::string ignored;
            (void)run_tool(kXcrun, std::vector<std::string>{"simctl", "terminate", sim.udid, d.bundle_id}, kStopSeconds, simulator_check(sim.udid), t, ignored);
        };
        return run_app(d, kXcrun, simctl_launch_args(sim.udid, d.bundle_id, d.arguments), environment, simulator_check(sim.udid), true, report.nonce, stop, report, exit_code, error);
    }
    // the device chosen before the build and no other; the list says whether it is still there and takes a build
    if (d.device.empty()) { error = "no device was chosen before the build"; return false; }
    DeviceList listed;
    build::Device device;
    if (!build::list_devices("ios", DeviceQuery{}, listed, error)) return false;
    if (std::none_of(listed.devices.begin(), listed.devices.end(), [&](const build::Device& x) { return x.id == d.device; })) {
        error = "the device " + (d.device_name.empty() ? d.device : d.device_name + " (" + d.device + ")") + ", chosen before the build, is no longer connected: connect it and run the command again";
        return false;
    }
    if (!build::choose_device("ios", listed, d.device, device, error)) return false;
    report.device = device.id;
    report.device_name = device.name;
    // the profile's devices are checked before anything reaches the device
    if (d.signed_profile) {
        Profile p;
        p.name = d.profile_name;
        p.all_devices = d.all_devices;
        p.devices = d.profile_devices;
        if (!check_profile_device(p, device.id, error)) return false;
    }
    ToolRun r;
    if (d.install) {
        if (!run_tool(kXcrun, devicectl_install_args(device.id, d.app), kInstallSeconds, kDeviceCheck, r, error)) return false;
        if (r.exit_code != 0) { error = "xcrun devicectl device install app --device=" + device.id + " failed: " + last_line(r.output) + "; " + std::string(kDeviceCheck); return false; }
        report.installed = true;
        say(d, "installed " + d.bundle_id + " on the device " + device.name + " (" + device.id + ")\n");
    }
    if (!d.launch) return true;
    say(d, "launching " + d.bundle_id + " on the device " + device.name + "\n");
    return run_app(d, kXcrun, devicectl_launch_args(device.id, d.bundle_id, d.arguments), environment, kDeviceCheck, true, report.nonce, {}, report, exit_code, error);
}

}  // namespace jage::build::ios::detail
