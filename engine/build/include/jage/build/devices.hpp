#pragma once
// The devices a build installs on and starts: a platform's device list and the launcher of its --install and --launch (manual 28, "Devices and Build & Run").
#include <atomic>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

namespace jage::build {

// One device as a platform's tool lists it; `why` says what keeps a device that is not usable from a build.
struct Device {
    std::string id, name, model, state, os, detail;
    bool usable = false;  // a build of the project installs on it: its own answers say so
    std::string why;
    bool asked = false;  // the device itself answered, or the platform's list tells its system
    bool ready = false;  // its state lets it be asked
    bool first = false;  // set by choose_device's refusal: nobody named it, and no build of this user went to it yet
};
// Whether nothing known keeps a build from the device: one that was not asked yet counts when it is ready to be.
[[nodiscard]] inline bool may_take(const Device& d) noexcept { return d.usable || (d.ready && !d.asked); }
struct DeviceList {
    std::vector<Device> devices;
    std::string tool;   // the program that listed them (the adb in use)
    std::string named;  // the device ANDROID_SERIAL names when the query names none
    bool idle = false;  // running_only and no adb server answers: nothing was listed
};
struct DeviceQuery {
    std::string device;   // --device: the serial, name or model of the one device that is asked about itself; empty: ANDROID_SERIAL, else none is
    std::string project;  // its ABIs decide what is usable; empty: the engine's defaults
    std::string sdk;      // a build's --sdk, searched first for the tool
    int list_seconds = 5, read_seconds = 3;  // the limits of the list and of each read of one device
    const std::atomic<bool>* stop = nullptr;  // set by another thread: the list ends at once with an error
    bool running_only = false;  // a list nobody asked for: no adb server is started for it, see DeviceList::idle
};
using DeviceLister = bool (*)(const DeviceQuery& query, DeviceList& out, std::string& error);
// An exporter's --install and --launch after the build's report, as Exporter::launch: to the device of `result.device`, which was chosen before the build.
using DeviceLauncher = bool (*)(const BuildOptions& options, const BuildResult& result, bool json, core::json::Object& report, int& exit_code, std::string& error);

// Asks one listed device for its system and ABIs; a platform whose list tells them has none.
using DeviceReader = bool (*)(const DeviceQuery& query, const DeviceList& list, Device& device, std::string& error);

struct DevicePlatformEntry {
    std::string_view platform;
    DeviceLister list = nullptr;
    DeviceLauncher launch = nullptr;
    DeviceReader read = nullptr;
};
// The platforms whose devices this program lists and starts apps on, one static registry of build; the host tools register them.
extern core::Registry<DevicePlatformEntry> device_platform_registry;
#define JAGE_DEVICE_PLATFORM(name, lister, ...) JAGE_REGISTER(::jage::build::device_platform_registry, ::jage::build::DevicePlatformEntry{name, lister, __VA_ARGS__})
[[nodiscard]] const DevicePlatformEntry* find_device_platform(std::string_view platform) noexcept;
// "android": the platforms with a device list, for errors and usage.
[[nodiscard]] std::string device_platform_names();
// The devices of `platform`; false when the platform lists none here or its tool is missing or does not answer.
[[nodiscard]] bool list_devices(std::string_view platform, const DeviceQuery& query, DeviceList& out, std::string& error);
// The step a person takes when no device is listed.
[[nodiscard]] std::string connect_steps(std::string_view platform);
// The listed devices `wanted` names by serial, name or model, else those whose name differs in punctuation alone (adb writes SM-G556B as SM_G556B).
[[nodiscard]] std::vector<std::size_t> named_devices(const DeviceList& list, std::string_view wanted);
// What a --device without a value is told: a script's unset variable must not become a free choice.
inline constexpr std::string_view kEmptyDevice = "--device is empty: name a device by its serial, UDID or name, or leave the option out";
// False with the sentence when `wanted` names no listed device or several.
[[nodiscard]] bool check_named(std::string_view platform, const DeviceList& list, std::string_view wanted, std::string& error);
// The index of the device a build takes when nobody names one, or npos: the one Android device that is connected, elsewhere the one usable device.
[[nodiscard]] std::size_t only_device(std::string_view platform, const DeviceList& list) noexcept;
// The device of --device, else ANDROID_SERIAL's, among the listed ones, else only_device's; the refusal lists what is connected.
// Only_device's is taken when device_taken knows it; else the refusal names it, and `out` is that device with `first` set.
[[nodiscard]] bool choose_device(std::string_view platform, const DeviceList& list, std::string_view wanted, Device& out, std::string& error);
// The list and the choice for a build: no device but the chosen one is asked about itself.
[[nodiscard]] bool pick_device(std::string_view platform, const DeviceQuery& query, DeviceList& list, Device& out, std::string& error);
// The devices builds of this user went to, by serial or UDID: devices.json below export_home(), never in a project.
[[nodiscard]] bool device_taken(std::string_view platform, std::string_view id);
[[nodiscard]] bool take_device(std::string_view platform, std::string_view id, std::string& error);
// The refusal of a device nobody said yes to; an MCP caller reads that its own word is for one build and is not kept.
[[nodiscard]] std::string first_build_sentence(std::string_view name, std::string_view id);
// pick_device for an exporter's check before the build; the device counts as taken from then on, unless an MCP call builds. False with out.first: name `out`.
[[nodiscard]] bool choose_for_build(std::string_view platform, const DeviceQuery& query, DeviceChoice& out, std::string& error);
// The result of a refusal that asks for a device: {"first_device": {"id", "name"}}, null without one.
[[nodiscard]] core::json::Value first_device_json(const DeviceChoice& choice);
// The answer of jage engine devices --json and device.list: platform, devices[], tool, and connect when the list is empty.
[[nodiscard]] core::json::Value devices_json(std::string_view platform, const DeviceList& list);

namespace android {

// The adb a device call uses: <sdk option>/platform-tools, ANDROID_HOME/platform-tools, the module's platform-tools that pass the quick check.
struct Adb {
    std::string path, source;  // source: option, environment or module
};
[[nodiscard]] bool find_adb(std::string_view sdk_option, std::string_view tool_home, Adb& out, std::string& error);
// One line of `adb devices -l` below its header: the serial, the state (two words for "no permissions") and the key:value fields.
struct AdbLine {
    std::string serial, state, detail, model, device, transport;
};
[[nodiscard]] std::vector<AdbLine> parse_adb_devices(std::string_view text);
// Whether a device in the state `device` takes a build of a project with `abis`: API level from kMinSdk, one of its ABIs among the project's.
[[nodiscard]] bool device_takes(int api_level, std::span<const std::string> device_abis, std::span<const std::string> project_abis, std::string& why);
// The sentence of a device state other than `device`.
[[nodiscard]] std::string state_sentence(const AdbLine& line);
// player.android_abis of the project, the engine's defaults without a project or without the member.
[[nodiscard]] std::vector<std::string> project_abis(std::string_view project);
// The devices of `adb devices -l`; only the one the query or ANDROID_SERIAL names is asked about itself.
[[nodiscard]] bool list_devices(const DeviceQuery& query, DeviceList& out, std::string& error);

// What --install and --launch do with a built APK.
struct Deploy {
    std::string adb, serial, name, apk, package;
    bool install = false, launch = false;
    std::vector<std::string> arguments;  // the intent's jage.args
    int launch_seconds = 600;
    int state_seconds = 5, install_seconds = 300, clear_seconds = 10, start_seconds = 60;  // the limits of get-state, install, logcat -c and am start
    const std::atomic<bool>* stop = nullptr;  // set by another thread: the running call is killed and the deploy fails
    std::function<void(std::string_view line, bool app)> echo;  // the step's lines (app false) and the app's log lines
};
struct DeployReport {
    bool installed = false, launched = false, exit_line = false;
};
// The calls of device_smoke.py: get-state, install -r -t, logcat -c, am start -S -W, the log of the tag jage until "jage_android_main returned <code>".
[[nodiscard]] bool deploy(const Deploy& d, DeployReport& report, int& exit_code, std::string& error);
// am start's command as one shell line, each word quoted; the arguments as the intent's string array, a comma escaped.
[[nodiscard]] std::string start_command(std::string_view package, std::span<const std::string> arguments);
}  // namespace android

namespace ios {
// The iOS devices of `xcrun devicectl list devices --json-output`, simulators and other systems left out: usable when it trusts this Mac, is connected,
// has Developer Mode on and runs the bundle's minimum iOS; `why` names the step otherwise.
[[nodiscard]] bool parse_device_list(std::string_view json, DeviceList& out, std::string& error);
[[nodiscard]] bool list_devices(const DeviceQuery& query, DeviceList& out, std::string& error);
}  // namespace ios
}  // namespace jage::build
