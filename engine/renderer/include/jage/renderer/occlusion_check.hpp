#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// `jage occlusion check` (manual 15, "Sealed cells"): a camera flight drawn with the portal walk and occlusion culling off, then in
// each other state; a frame that differs from the first state's names a cell that is not sealed or a door whose leaf is missing.
struct FlightKey { std::uint64_t frame = 0; double x = 0, y = 0, z = 0, yaw = 0, pitch = 0; };  // manual 26, "Camera flights"
struct SunArc {
    float min_height = 0, max_height = 0, min_heading = 0, max_heading = 0;
};
[[nodiscard]] bool parse_sun_arc(std::span<const std::string_view> args, SunArc& arc);
[[nodiscard]] std::string sunlight_leak(Renderer& renderer, const SunArc* arc = nullptr);

struct OcclusionCheckState {
    std::string name;                 // "portals", "occlusion", "both"
    std::uint32_t frames = 0, differing = 0;
    std::uint64_t first_frame = 0;    // the first differing frame
    std::uint64_t first_pixels = 0;   // its pixels apart
    std::uint64_t portal_culled = 0, occlusion_culled = 0;  // over the flight
    std::uint32_t cells = 0, portals = 0;
    std::string sun_leak;
};
// Loads the scene into a fresh renderer and world, the settings it draws with in `settings`.
using OcclusionCheckLoad = std::function<bool(Renderer& renderer, ecs::World& world, RenderSettings& settings, std::string& error)>;
[[nodiscard]] bool occlusion_check(rhi::Device& device, const OcclusionCheckLoad& load, std::span<const FlightKey> keys, std::uint32_t width, std::uint32_t height,
                                   std::vector<OcclusionCheckState>& out, std::string& error, const SunArc* arc = nullptr);
// A flight's keys from an input script's camera steps, sorted by frame.
[[nodiscard]] bool read_flight_keys(const core::json::Value& script, std::vector<FlightKey>& out, std::string& error);

}  // namespace jage::renderer
