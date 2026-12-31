// The fly-through that measures every anti-aliasing choice (manual 15, "The fly-through"): what `jage aa flight`, its probe and the tests share.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/renderer/aa_scene.hpp"

namespace jage::renderer {

// One anti-aliasing choice: a name with fields behind colons, "temporal:sharpness=0.15:scale=0.75:bias=auto".
struct AaFlightMethod {
    std::string name;
    RenderSettings settings;  // the anti-aliasing, scale, upscaler, sharpness and mip bias are read
};
// Names: none, fxaa, msaa2, msaa4, temporal, temporal-low, fsr-<mode>, and tier-<quality tier> for what the tier sets.
// Fields: sharpness 0 to 1, scale 0.5 to 1, bias auto or -2 to 0, filter bilinear or bicubic.
[[nodiscard]] bool parse_aa_flight_method(std::string_view text, AaFlightMethod& out, std::string& error);
inline constexpr std::string_view kAaFlightMethods = "none,fxaa,msaa4,temporal-low,temporal,tier-low,tier-medium,tier-high";

// A method over the flight's frames 57 to 64, and over frame 104 after 38 frames at rest, against the ground truth (16 offsets of a frame,
// each reading the texture levels of four times the resolution). A value that found no pixel stays -1.
struct AaFlightRow {
    std::string name, refused;       // why the device does not run it, empty when it does
    float mip_bias = 0;
    double edge_mean = -1, edge_p95 = -1;            // pixels between an edge's place and the truth's, in motion
    double edge_rest_p95 = -1;
    double line_p5 = -1, line_broken = -1;           // the wires and masts: the 5th percentile of their contrast over the truth's; the share below a half
    double line_rest_p5 = -1, line_rest_broken = -1;
    double trail_mean = -1, trail_p95 = -1;          // levels where the figure was in the last eight frames and is no longer
    double figure_edge = -1;                         // levels the figure's outline is off in motion, a pixel to each side
    double flicker_foliage = -1, flicker_rest = -1;  // levels the error changes from frame to frame: grass and leaves in motion, the whole frame at rest
    double sharp_foliage = -1, sharp_solid = -1;     // acutance over the truth's in motion: grass and leaves, everything else
    double sharp_rest_foliage = -1, sharp_rest_solid = -1;
    double error_motion = -1, error_rest = -1;       // the mean difference in levels
    std::uint64_t edges = 0, line_points = 0, trail_pixels = 0;
};
struct AaFlightRun {
    std::uint32_t width = 1920, height = 1080;
    std::vector<AaFlightMethod> methods;
    std::string out;  // a directory for the frames 64 and 104 of every method and the truth as PNG; empty: none
};
[[nodiscard]] bool measure_aa_flight(rhi::Device& device, const AaFlightRun& run, std::vector<AaFlightRow>& rows, std::string& error);

// The metrics on one luminance frame in display levels (row-major), for the tests.
// The distance in pixels between a clean edge's place in `frame` and in `truth`, appended for every edge pixel of the truth.
void aa_edge_offsets(std::span<const float> frame, std::span<const float> truth, std::uint32_t width, std::uint32_t height, std::vector<float>& out);
// The contrast of a line from (x0, y0) to (x1, y1) in pixels over the truth's, appended for every point along it on an even ground.
void aa_line_contrast(std::span<const float> frame, std::span<const float> truth, std::uint32_t width, std::uint32_t height, double x0, double y0, double x1, double y1, std::vector<float>& out);

int cmd_aa_flight(std::span<const std::string_view> args);
// The test-scene probe renderer/aa-flight.
[[nodiscard]] bool probe_aa_flight();

}  // namespace jage::renderer
