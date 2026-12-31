// The compile requests of the splash's stages (manual 16, "Splash screen"): an engine brings them compiled (manual 07, "The shaders an engine brings").
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/shaders/compiler.hpp"

namespace jage::splash {

// The six stages: three files, a vertex and a fragment entry each.
struct StageName { std::string_view file, entry; bool vertex; };
[[nodiscard]] const std::vector<StageName>& stage_names();
[[nodiscard]] shaders::CompileRequest stage_request(std::string_view file, std::string_view entry, bool vertex, shaders::Target target, std::string site);
[[nodiscard]] std::vector<shaders::CompileRequest> stage_requests(shaders::Target target, std::string_view site);

}  // namespace jage::splash
