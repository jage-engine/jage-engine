#pragma once
#include "jage/renderer/exposure.hpp"

namespace jage::renderer {

// The exposure acceptance scenes (manual 15, "Exposure acceptance scenes"), built from the engine's own meshes: Interior is a dark
// wood-panelled room lit by 16 small lamps with a door and a window onto a sunlit exterior; Forest is alpha-tested cards over bright ground.
enum class ExposureSceneKind : std::uint8_t { Interior, Forest };
struct ExposureScene {
    ExposureSceneKind kind = ExposureSceneKind::Interior;
    ecs::Entity camera, sun, environment;
    std::vector<ecs::Entity> lamps;
};
[[nodiscard]] bool build_exposure_scene(Renderer& renderer, ecs::World& world, ExposureSceneKind kind, ExposureScene& out, std::string& error);
// The camera at `seconds` of the scene's path: Interior walks from the room out of the door and back in, Forest pans under the canopy.
void place_exposure_camera(ecs::World& world, const ExposureScene& scene, double seconds);
[[nodiscard]] double exposure_path_seconds(ExposureSceneKind kind) noexcept;
// Whether the Interior path is inside the room at `seconds` (outside: false); the Forest path is always "inside" its canopy.
[[nodiscard]] bool exposure_path_inside(ExposureSceneKind kind, double seconds) noexcept;

struct ExposureWalkOptions {
    ExposureSceneKind kind = ExposureSceneKind::Interior;
    RenderSettings settings;            // size, profile keys, auto_exposure, display_transform
    double fps = 30;
    std::uint32_t frames = 0;           // 0: the whole path
    bool timing = false;                // frames through one graph with GPU timestamps instead of image readbacks
    std::vector<std::uint32_t> keep;    // frames whose sRGB8 image is kept
};
struct ExposureWalkFrame {
    double seconds = 0;
    float ev100 = 0, target_ev100 = 0, metered_ev100 = 0;
    bool inside = true, histogram = false;
    bool mean = false;        // the frame metered with the fragment mean (manual 15, "Floor forms and float target fallbacks")
    double clipped = 0;       // share of pixels whose sRGB8 output has a channel at 255
    double mean_display = 0;  // mean display-linear luminance of the pixels that did not clip
    double histogram_gpu_ms = 0, exposure_gpu_ms = 0, frame_gpu_ms = 0, frame_cpu_ms = 0, exposure_cpu_ms = 0;
    std::uint32_t latency = 0, passes = 0;
};
struct ExposureWalk {
    std::vector<ExposureWalkFrame> frames;
    std::vector<std::vector<std::uint8_t>> kept;  // in the order of `keep`, settings.width x settings.height RGBA8
};
[[nodiscard]] bool run_exposure_walk(rhi::Device& device, const ExposureWalkOptions& options, ExposureWalk& out, std::string& error);

}  // namespace jage::renderer
