#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"

namespace jage::core {

// The engine a project is pinned to (project.json "engine" member; manual 28, "The engine a project is made with").
struct EnginePin {
    std::string version;           // SemVer, e.g. "0.1.0-dev" or "0.2.0"
    std::string commit;            // 7 to 40 lowercase hex digits, "<commit>-m<12 hex>" with engine modules; empty: the released version alone names the engine
    std::uint64_t revision = 0;    // commit count reachable from commit (0 when unknown); orders the builds of one version
    std::string compatible_from;   // optional inclusive SemVer lower bound
    std::string compatible_below;  // optional exclusive SemVer upper bound
    bool present = false;          // false: project.json has no "engine" member (unpinned)
};

// The running engine's own pin; present is false for a development version whose commit is unknown, which no pin can name.
[[nodiscard]] EnginePin current_engine_pin();
// True for 7 to 40 lowercase hex digits, "-m" and 12 more behind them for an engine with modules.
[[nodiscard]] bool engine_pin_commit_ok(std::string_view commit) noexcept;
// True when one of the two commits is a prefix of the other and both name the same modules, or none.
[[nodiscard]] bool engine_pin_commit_matches(std::string_view a, std::string_view b) noexcept;
// A released version: SemVer without a prerelease. It names one engine; every development build of a version shares it.
[[nodiscard]] bool engine_version_released(std::string_view version);
// Whether the pin names the engine of `version` and `commit`: by its commit where it has one, else by its released version.
[[nodiscard]] bool engine_pin_names(const EnginePin& pin, std::string_view version, std::string_view commit);
// "0.1.0-dev+7a8b9c0d1e2f", or "0.2.0" without a commit.
[[nodiscard]] std::string engine_pin_label(const EnginePin& pin);
// The command that installs the pinned engine from the configured feeds.
[[nodiscard]] std::string engine_pin_install_command(const EnginePin& pin);

// [from, below) in SemVer order; false for a text that is no version.
[[nodiscard]] bool engine_version_in_range(std::string_view version, std::string_view from, std::string_view below);
// Whether `pin` names a newer engine than the running one: by version, and between two builds of one version by revision when both are known.
[[nodiscard]] bool engine_pin_newer(const EnginePin& pin, std::string_view running_version, std::uint64_t running_revision);

// Parses and validates the optional top-level "engine" member of a project.json object; the refusal names the member.
[[nodiscard]] bool parse_engine_pin(const json::Value& project_json, EnginePin& out, std::string& error);
// Serialises `pin` into a JSON object, or null when `!pin.present`.
[[nodiscard]] json::Value engine_pin_json(const EnginePin& pin);

enum class EnginePinState : std::uint8_t {
    Unpinned,
    Match,
    Compatible,
    MismatchInstalled,
    NewerNotInstalled,
    Older,
};

struct EnginePinCheck {
    EnginePinState state = EnginePinState::Unpinned;
    EnginePin pin;
    std::string installed_folder;  // <home>/<commit>/engine when the pinned engine is installed for this user
    std::string installed_commit;  // full commit of the installed match
    std::string message;           // empty when allowed; what to do when stopped
    std::string fix;               // the first command of `message`
    bool newer = false;            // the pinned engine is newer than this one, so this one cannot update the project
    bool ignored_by_env = false;
    [[nodiscard]] bool allowed() const noexcept {
        return state == EnginePinState::Unpinned || state == EnginePinState::Match || state == EnginePinState::Compatible || ignored_by_env;
    }
};

// State table for project commands against a running engine (manual 28, "The engine a project is made with").
[[nodiscard]] EnginePinCheck evaluate_engine_pin(const EnginePin& pin, std::string_view running_version, std::string_view running_commit,
                                                 std::uint64_t running_revision, std::string_view installed_folder,
                                                 std::string_view installed_commit, std::string_view command_hint,
                                                 std::span<const std::string> several = {});  // the installed engines a pin names when it names more than one

[[nodiscard]] std::string_view engine_pin_state_name(EnginePinState state) noexcept;

}  // namespace jage::core
