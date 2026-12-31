#pragma once
#include "jage/renderer/texture_draw.hpp"

namespace jage::renderer {

// Acceptance scene renderer for `jage texture-draw scene <brush|max|min|mask|stamp|clip>`, probes and tests.
[[nodiscard]] bool render_texture_draw_scene(Renderer& renderer, std::string_view scene_name, std::uint32_t width,
                                             std::uint32_t height, std::vector<std::uint8_t>& rgba8, std::string& error);

// A material-draw acceptance scene <blit|graph|procedural|ping-pong|mesh> read back as 64 x 64 premultiplied RGBA8, rows top-down.
[[nodiscard]] bool render_material_draw_scene(Renderer& renderer, std::string_view scene_name, std::vector<std::uint8_t>& rgba8, std::string& error);

}  // namespace jage::renderer
