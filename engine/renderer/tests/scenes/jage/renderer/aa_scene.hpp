// The temporal anti-aliasing's acceptance scenes and metrics (manual 15, "Temporal anti-aliasing scenes"): what `jage aa` and the tests share.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

enum class AaSceneKind : std::uint8_t { Still, Edge, Pan, Character, Particles, Split, GraphCard, Flight, Run, Turn };
[[nodiscard]] bool parse_aa_scene_kind(std::string_view name, AaSceneKind& out) noexcept;
[[nodiscard]] std::string_view aa_scene_kind_name(AaSceneKind kind) noexcept;

struct AaSceneOptions {
    bool dof = false;          // depth of field before the resolve
    bool motion_blur = false;  // motion blur after it
    bool late_opaque = false;  // pan: a panel of render queue 2990 before the sky
    bool apart = false;        // split: the lower view turns to a figure outside the frame view
    bool mover = true;         // edge, character, particles, flight: the bar, the figure, the sprites are in the scene
    bool foliage = true;       // flight: the grass and the trees are in the scene
    bool wires = true;         // flight: the wires and masts used to measure contrast
    bool leaves = false;       // run: cut-out leaves between the figure and the wall
    std::uint8_t pair = 0;     // the mesh pairs: 0 LOD A fading over LOD B, 1 LOD A alone, 2 LOD B alone
};

// A rectangle of pixels, x1 and y1 one past the last.
struct AaRect { std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

struct AaScene {
    AaSceneKind kind = AaSceneKind::Still;
    AaSceneOptions options;
    std::uint32_t width = 320, height = 180;
    ecs::Entity camera, lower_camera, mover;
    schema::Vec3 eye{};
    float pitch = 0, yaw = 0;
    float yaw_step = 0;          // degrees a frame (pan)
    float mover_step = 0;        // metres a frame along x (edge, character, particles; run: the camera's as well)
    schema::Vec3 mover_start{};
    float mover_half_width = 0;  // metres
    AaRect pane{}, panel{};      // the reactive pane's and the late panel's pixels in the scene's pose of frame 64
    // The mesh pairs of the still scene: LOD A dissolving at a fade over LOD B inside it, drawn without entities.
    struct Pair { schema::Vec3 centre{}; float fade = 0; AaRect inner{}; };
    Pair pairs[2];
    std::uint32_t pair_count = 0;
    std::shared_ptr<std::uint32_t> pose_frame;  // character: the frame the figure's pose source reads
    ecs::Entity sprites[4];                     // particles: one per blend mode, in BlendMode's order
    float sprite_x[4] = {0, 0, 0, 0};           // their places along x at frame 56.5, metres
    struct Line { schema::Vec3 a, b; };
    std::vector<Line> lines;                    // flight: the wires' and masts' ends
};

// The scene into an empty world, for a frame of width x height; the speeds in pixels a frame hold at that size.
[[nodiscard]] bool build_aa_scene(Renderer& renderer, ecs::World& world, AaSceneKind kind, const AaSceneOptions& options, std::uint32_t width, std::uint32_t height, AaScene& out, std::string& error);
// The scene's pose at a frame, counted from 1.
void step_aa_scene(ecs::World& world, const AaScene& scene, std::uint32_t frame);
// The flight's camera: it moves up to frame kAaFlightRest and stands from there on.
inline constexpr std::uint32_t kAaFlightRest = 66;
void aa_flight_camera(std::uint32_t frame, schema::Vec3& eye, float& yaw) noexcept;
// The scene's draws without entities (the mesh pairs), before every render of a frame.
void draw_aa_scene(Renderer& renderer, const AaScene& scene);
// The settings of a metric run: no grain or dithering, the Neutral transform, no ambient occlusion or contact shadows, no sharpening, no mip bias.
[[nodiscard]] RenderSettings aa_scene_settings(std::uint32_t width, std::uint32_t height);
// The least frame width a scene measures at: its mover is inside the frame at frame 64 with the columns read beside it (16 for a scene without one).
[[nodiscard]] std::uint32_t aa_scene_least_width(AaSceneKind kind, std::uint32_t height) noexcept;
// The bar's centre and half width in pixels at a frame (edge).
void aa_scene_bar_pixels(const AaScene& scene, std::uint32_t frame, double& centre, double& half_width) noexcept;

// A display-encoded level (0 to 255, not rounded) of a linear output value.
[[nodiscard]] double aa_level(double linear) noexcept;
// The mean absolute difference in levels between a frame (linear RGBA floats) and a ground truth (levels, three a pixel) over a rectangle or a mask.
[[nodiscard]] double aa_error(std::span<const float> frame, std::span<const double> truth, std::uint32_t width, const AaRect& region, std::span<const std::uint8_t> mask = {});
// The squared central differences of the luminance in x and y, in levels, summed over the frame or a mask: the frame's sum over the ground truth's.
[[nodiscard]] double aa_acutance(std::span<const float> frame, std::span<const double> truth, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> mask = {});
// Over consecutive frames, per pixel the largest difference between two that follow each other: the mean and the 99.9th percentile pixel.
void aa_ripple(std::span<const std::vector<float>> frames, double& mean, double& percentile, std::span<const std::uint8_t> mask = {});

// One scene's measurements at one quality (manual 15, "Temporal anti-aliasing scenes"); a value a run does not measure stays -1.
struct AaMeasure {
    double e_temporal = -1, e_none = -1, e_msaa4 = -1, e_fxaa = -1;
    double ripple_mean = -1, ripple_percentile = -1;
    double floor_ripple_mean = -1, floor_ripple_percentile = -1;  // the same run with RenderSettings::aa_temporal_floor
    double floor_e = -1, floor_e_panel = -1, floor_e_silhouette = -1;  // moving content under it: pan, its late panel, the figure
    double e_pane = -1, e_pane_none = -1;
    double e_panel = -1, e_panel_none = -1;
    double acutance = -1, acutance_resolve = -1;  // still, pan: frame 64 with the sharpening at the run's sharpness, and the resolve alone
    double e_sharp = -1, e_panel_sharp = -1;      // still, pan: E with the sharpening, and on the late panel
    double trail_1 = -1, trail_4 = -1;
    double band_deviation = -1;
    double e_silhouette = -1, e_silhouette_none = -1;  // edge, character: E over the mover's pixels, frames 49 to 64
    double contribution[4] = {-1, -1, -1, -1};         // particles: C per blend mode, in BlendMode's order
    double reactive[4] = {-1, -1, -1, -1};             // particles: the reactive value in each sprite's middle
    double fade_distance[2] = {-1, -1};  // the mesh pairs' regions against the blend of their two levels' ground truths
    double pair_ripple_percentile = -1;
    double split_left_difference = -1, split_right_difference = -1;
    // run, turn: E over the hard edges (the figure's outline; every strong step of the truth), frames 49 to 64
    double e_edges = -1, e_edges_none = -1, e_edges_msaa4 = -1;
    double e_cut[4] = {-1, -1, -1, -1}, e_cut_none[4] = {-1, -1, -1, -1}, e_cut_msaa4[4] = {-1, -1, -1, -1};  // the same on the frames 57 to 60 after a camera cut on frame 57
    double kept = -1, dropped_velocity = -1, dropped_depth = -1;  // over those edges: the history's mean share, and the pixels that lost it by either test
    std::uint32_t history_resets = 0;
    std::uint64_t aa_bytes = 0;
    std::vector<float> frame_24, frame_64;  // the method's frames, linear floats
    std::vector<double> truth_64;           // levels, three a pixel
};
struct AaRun {
    AaSceneKind kind = AaSceneKind::Still;
    AaSceneOptions options;
    AaTemporalQuality quality = AaTemporalQuality::High;
    std::uint32_t width = 320, height = 180;
    float scale = 1;              // the render scale: every value is of the frame after a bilinear upscale, the ground truth's too
    bool compare_methods = true;  // the runs with four samples and with FXAA (still)
    std::string out;              // run, turn: a directory for the 64 frames of the method and of four samples and the last one's truth as PNG; empty: none
    float sharpness = RenderSettings{}.aa_sharpness;  // still, pan: the sharpened run's aa_sharpness (0: no such run); every other value is of the resolve alone
};
[[nodiscard]] bool measure_aa_scene(rhi::Device& device, const AaRun& run, AaMeasure& out, std::string& error);

// A frame of display-encoded bytes as <directory>/<name>.png; an empty directory writes nothing.
[[nodiscard]] bool write_aa_frame(const std::string& directory, const std::string& name, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba, std::string& error);
// The method's frame as the reference files hold it: four bytes a pixel, display encoded.
[[nodiscard]] std::vector<std::uint8_t> aa_reference_bytes(std::span<const float> frame);
// aa-temporal-still.rgba or aa-temporal-edge.rgba with the backend's suffix before the extension.
[[nodiscard]] std::string aa_scene_reference_name(AaSceneKind kind, rhi::Backend backend);

// The test-scene probe renderer/aa-temporal.
[[nodiscard]] bool probe_aa_temporal();

}  // namespace jage::renderer
