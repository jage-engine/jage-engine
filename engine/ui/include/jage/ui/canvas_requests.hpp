#pragma once
#include <string_view>
#include <vector>

#include "jage/shaders/compiler.hpp"

namespace jage::ui {

// Every shader request the canvas renderer and jage-shaderc make for `target` (manual 13, "Canvas shaders").
[[nodiscard]] std::vector<shaders::CompileRequest> canvas_requests(shaders::Target target);
// The table's request for `entry` ("vsMain", "fsMain", "vsFull", "fsResolve"); an empty source path for any other name.
[[nodiscard]] shaders::CompileRequest canvas_request(shaders::Target target, std::string_view entry);

}  // namespace jage::ui
