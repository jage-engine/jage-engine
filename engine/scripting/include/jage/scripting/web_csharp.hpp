#pragma once
// C# in a web module (manual 22, "C# in the browser"): Mono's multithreaded browser runtime, linked statically, hosts the game's IL.
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scripting::web {

// Starts the runtime once per module with the framework and game assemblies of `assemblies_dir` (a folder the module's file calls read)
// and loads `game_assembly` ("TestGame"), so the game's native entries (jage_game_entry, jage_game_exit) reach its code.
[[nodiscard]] bool start_csharp(std::string_view assemblies_dir, std::string_view game_assembly, std::string& error);
// The milliseconds the last start took, the runtime's start and the game's load; -1 before one.
[[nodiscard]] double start_milliseconds() noexcept;

}  // namespace jage::scripting::web

JAGE_FP_STRICT_END
