#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/engine_pin.hpp"

namespace jage::platform {

inline constexpr std::string_view kEnginesFolder = "engines";
// Where this user's engines live (<home>/<commit>/engine): `override_home`, else JAGE_EXPORT_HOME, else kEnginesFolder in the engine's user folder.
[[nodiscard]] std::string engines_home(std::string_view override_home = {});

// The one installed engine under `home` that `pin` names: by its commit, or of a pin without one by the released version its engine.json names.
// False with `several` holding the commits when the pin names more than one.
[[nodiscard]] bool find_pinned_engine(std::string_view home, const core::EnginePin& pin, std::string& folder, std::string& full_commit,
                                      std::vector<std::string>* several = nullptr);

// Reads and validates ONLY `project_folder/project.json`'s optional "engine" member (< 1 ms, no other file touched).
[[nodiscard]] bool read_project_engine_pin(std::string_view project_folder, core::EnginePin& out, std::string& error);

// The state of `pin` against the running engine, with the pinned engine looked up under `override_home` (empty: engines_home).
[[nodiscard]] core::EnginePinCheck engine_pin_state(const core::EnginePin& pin, std::string_view command_hint, std::string_view override_home = {});

// Why the project is not to be played, built or updated now: a file step was cut short or runs at this moment, so its files are half way.
// Empty without one; a running step gets two seconds to end. The editor, `jage edit` and `jage project update` take a step cut short back.
[[nodiscard]] std::string unfinished_file_step(std::string_view project_folder);

// Judges only the pin (honours JAGE_ENGINE_PIN=ignore unless release_build): for the editor, which takes unfinished file steps back itself.
// Returns false with `error` when project.json has an invalid "engine" member or the pin stops the command.
[[nodiscard]] bool judge_project_engine_pin(std::string_view project_folder, std::string_view command_hint, bool release_build,
                                            core::EnginePinCheck& out, std::string& error, std::string_view override_home = {});

// The same for every other command: an unfinished file step refuses first, since the files and the pin are then of two states.
[[nodiscard]] bool check_project_engine_pin(std::string_view project_folder, std::string_view command_hint, bool release_build,
                                            core::EnginePinCheck& out, std::string& error, std::string_view override_home = {});

// The same for a command that writes into the project and has nothing to say but the refusal.
[[nodiscard]] bool check_project_engine_pin(std::string_view project_folder, std::string_view command_hint, std::string& error);

// Executable path inside an installed engine folder (<folder>/bin/jage[.exe]).
[[nodiscard]] std::string installed_engine_program(std::string_view engine_folder);

}  // namespace jage::platform
