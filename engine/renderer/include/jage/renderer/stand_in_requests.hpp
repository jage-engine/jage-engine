// The compile requests of the stand-in surfaces (manual 15, "Stand-in surfaces"): a start asks for them before its first picture, an
// engine brings them compiled (manual 07, "The shaders an engine brings").
#pragma once
#include <string_view>
#include <vector>

#include "jage/shaders/compiler.hpp"

namespace jage::renderer {

// Every stage in every form a frame binds; `shadow_define` is the packing a device without a 32-bit float shadow atlas compiles with.
[[nodiscard]] std::vector<shaders::CompileRequest> stand_in_requests(shaders::Target target, std::string_view shadow_define = {});
// Those of the plain water surface alone (manual 37, "Water while programs are being made").
[[nodiscard]] std::vector<shaders::CompileRequest> plain_water_requests(shaders::Target target, std::string_view shadow_define = {});

}  // namespace jage::renderer
