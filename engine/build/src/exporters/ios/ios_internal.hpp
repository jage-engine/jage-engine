#pragma once
// The iOS exporter's steps around the bundle: Xcode's tools with a time limit, the signature, install and launch (manual 28, "iOS").
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/codesign.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/run_tool.hpp"

namespace jage::build::ios::detail {

using build::command_line;
using build::last_line;
using build::ToolRun;
// build::run_tool as a client call in the caller's process tree, so an operation's cancel ends it, with `environment` (NAME=value) added;
// `echo` gets each chunk and true from it stops the run 10 s later; `keep` bounds the output kept to its tail. False when it does not start or runs over.
[[nodiscard]] bool run_tool(std::string_view program, std::span<const std::string> args, int seconds, std::string_view check, ToolRun& out, std::string& error,
                            const std::function<bool(std::string_view chunk, const std::string& output)>& echo = {}, std::span<const std::string> environment = {}, std::size_t keep = 0);
// A path a tool never reads as an option: one that starts with a dash gets ./ before it.
[[nodiscard]] std::string safe_path(std::string_view path);

// The signature a build asks for: an identity with its provisioning profile and team, or none (ad hoc).
struct Signing {
    std::string identity, profile, team;
};
// The identity and profile checked before anything is written: the identity among this Mac's, the profile's identifier, team and date.
[[nodiscard]] bool check_signing(Variant variant, const Signing& s, std::string_view bundle_id, bool release, Identity& identity, Profile& profile, std::string& error);
// The one identity `wanted` names among the listed ones, with the option's texts: none, several (asking for the SHA-1).
[[nodiscard]] bool pick_identity(const std::vector<codesign::Report>& listed, std::string_view wanted, Identity& found, std::string& error);
// Nested code first, then the bundle, then its check, all through the signing component; `entitlements` empty: none; `development`: a development profile's.
[[nodiscard]] bool sign_bundle(std::string_view app, std::span<const std::string> nested, std::string_view identity, std::string_view entitlements, bool development, std::string& error);

// What --install and --launch do with a built bundle.
struct Deploy {
    Variant variant = Variant::Device;
    bool install = false, launch = false;
    std::string device, device_name, app, executable, bundle_id;  // `device`: the UDID chosen before the build; a simulator's UDID or name
    std::vector<std::string> arguments;
    int launch_seconds = 600;
    bool signed_profile = false;            // a device build signed with a profile: its devices are checked before the install
    bool all_devices = false;
    std::string profile_name;
    std::vector<std::string> profile_devices;
    bool quiet = false;                     // --json: every line of the step and the app's output go to stderr
    std::function<void(std::string_view line, bool app)> echo;  // set: the step's lines (app false) and the app's lines go here, one line each
};
// What the step did, for --json.
struct DeployReport {
    std::string device, device_name, nonce;
    bool installed = false, launched = false, exit_line = false;
};
// Installs and starts the app; `exit_code` is the app's, from its exit line or (Catalyst) its process.
[[nodiscard]] bool deploy(const Deploy& d, DeployReport& report, int& exit_code, std::string& error);

// The calls of the step, each argument as the tool gets it: an option-like device, bundle id or path never reads as an option.
[[nodiscard]] std::vector<std::string> simctl_install_args(std::string_view udid, std::string_view app);
[[nodiscard]] std::vector<std::string> simctl_launch_args(std::string_view udid, std::string_view bundle_id, std::span<const std::string> arguments);
[[nodiscard]] std::vector<std::string> devicectl_install_args(std::string_view device, std::string_view app);
[[nodiscard]] std::vector<std::string> devicectl_launch_args(std::string_view device, std::string_view bundle_id, std::span<const std::string> arguments);
// The variables the launcher hands the app: the launch's nonce under the tool's child prefix (SIMCTL_CHILD_, DEVICECTL_CHILD_, none).
[[nodiscard]] std::vector<std::string> launch_environment(Variant v, std::string_view nonce);

// A simulator of `xcrun simctl list devices available -j`.
struct SimDevice {
    std::string udid, name, state, type, runtime;
};
[[nodiscard]] bool parse_simulators(std::string_view json, std::vector<SimDevice>& out);
// The runtime of a simulator runs iOS 18.0 or newer (com.apple.CoreSimulator.SimRuntime.iOS-27-2).
[[nodiscard]] bool runtime_meets_minimum(std::string_view runtime) noexcept;
// --device (UDID or name, on a runtime of iOS 18 or newer), else the booted one, else the first iPad.
[[nodiscard]] bool choose_simulator(const std::vector<SimDevice>& all, std::string_view wanted, SimDevice& out, std::string& error);
}  // namespace jage::build::ios::detail
