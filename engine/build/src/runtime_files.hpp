#pragma once
// The files a player runtime leaves to its engine: runtime.json "engine_files" lists the folders, fonts and dotnet (manual 28, "The runtime").
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::build::detail {

// Whether the runtime at `dir` takes `folder` ("fonts", "dotnet") from the engine: runtime.json says so and the runtime holds none.
[[nodiscard]] bool from_engine(const std::string& dir, const core::json::Value& runtime_json, std::string_view folder);
// What puts right a player that does not fit the engine at `engine_root`: `tree_step` in a build tree, else the install of the platform's package.
[[nodiscard]] std::string runtime_remedy(std::string_view engine_root, std::string_view platform_name, std::string tree_step);
// The same for a player of another engine commit or version, by where `dir` lies.
[[nodiscard]] std::string runtime_rebuild_hint(const std::string& dir, std::string_view engine_root, std::string_view platform_name);
// Adds the engine's font library as fonts/<file>, without the faces of the editor alone.
[[nodiscard]] bool add_engine_fonts(std::vector<std::pair<std::string, std::string>>& files, std::string& error);
// Adds the .NET runtime of the engine's toolchain as dotnet/host and dotnet/shared; the part dotnet is fetched when the engine lacks it.
[[nodiscard]] bool add_engine_dotnet(std::vector<std::pair<std::string, std::string>>& files, std::string& error);

// Adds the engine's NativeAOT pack of the runtime's system (runtime.json "aot") as nuget/<pack>: a build on another system compiles the game with it.
[[nodiscard]] bool add_engine_native_pack(const core::json::Value& runtime_json, std::vector<std::pair<std::string, std::string>>& files, std::string& error);

}  // namespace jage::build::detail
