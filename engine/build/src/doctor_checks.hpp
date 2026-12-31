#pragma once
// The parts of jage doctor's checks a test calls with its own inputs (manual 01, "jage doctor").
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/codesign.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/platform_module.hpp"

namespace jage::build::doctor {

// install.launcher: <home>/current/bin/jage there, a regular file with the bytes of the current engine's bin/jage-launcher.
[[nodiscard]] Finding install_launcher_finding(std::string_view home);
// install.path: the first `jage` of the search path `path_env` against `self`, a launcher <home>/current/bin/jage as the engine it starts, links and junctions
// resolved, compared without case on Windows.
[[nodiscard]] Finding install_path_finding(std::string_view path_env, std::string_view self);
// exports.<platform>, exports.class.<class> once per class, exports.problems: the rows of platform_states for the scope's platforms.
void export_findings(const core::DoctorScope& scope, bool feeds_configured, const std::vector<PlatformState>& rows, const std::vector<std::string>& problems, std::vector<Finding>& out);
// Whether a variable's name says it may hold a secret, case-insensitively: JAGE_PACK_KEY_<name>, or TOKEN, PASS (PASSWORD, PASSPHRASE),
// SECRET, CREDENTIAL or _KEY in it; a plug-in's child gets every such variable empty.
[[nodiscard]] bool secret_name(std::string_view name);
// The variables a plug-in's child gets empty: the engine's secret variables and the two that name one, set or not, and each of `set` secret_name matches.
[[nodiscard]] std::vector<std::string> withheld_variables(std::span<const std::string> set);
// The answer of a plug-in's child (jage doctor --probe-plugin) read as any plug-in text: {"findings": [...]}, each id platform.<p>.<plain name>
// once, a severity, the texts through core::finding_text; false with the problem, nothing added.
[[nodiscard]] bool probe_answer(const std::string& platform_name, std::string_view answer, std::vector<Finding>& out, std::string& problem);
// The child's side: the platform's findings with its plug-in loaded in this process, as {"findings": [...]}.
[[nodiscard]] core::json::Value probe_plugin(const core::DoctorScope& scope, const std::string& platform_name);
// What signing.<platform> asks of this machine; a test passes its own.
struct SigningProbe {
    std::string host;  // the platform this machine is
    std::function<bool(codesign::Kind, std::vector<codesign::Report>&, std::string&)> identities;
    std::function<std::string(std::string_view)> env;  // a variable's value, empty when it is not set
};
// signing.<macos, windows, android>.identity and signing.macos.notary for the scope's platforms: the identities the signing component lists against the
// variable that names the release identity; the notary profile by its name alone.
void signing_findings(const core::DoctorScope& scope, const SigningProbe& probe, std::vector<Finding>& out);
// feed.<name>.token: each configured feed's access file against `now` (Unix seconds), a warning within 14 days; a plain token file names no expiry.
void token_findings(const std::vector<FeedSource>& sources, std::int64_t now, std::vector<Finding>& out);
// graphics.device from what making a device of the native backend gave.
struct GraphicsAnswer {
    bool made = false, software = false;
    std::string backend, device, error;  // the native backend's name; the device as rhi-info names it; the first error when none was made
};
[[nodiscard]] Finding graphics_finding(const GraphicsAnswer& answer);
// disk.<home|project>: the free bytes of the folder's volume, `read` false when they did not read.
[[nodiscard]] Finding disk_space_finding(std::string id, std::string_view what, const std::string& folder, bool read, std::uint64_t free);
// paths.length (Windows): the longest path below the export home against the 260 limit.
[[nodiscard]] Finding path_length_finding(const std::string& longest);
// The UTF-16 units of a UTF-8 path, which Windows' 260 counts.
[[nodiscard]] std::size_t windows_path_units(std::string_view utf8) noexcept;

}  // namespace jage::build::doctor
