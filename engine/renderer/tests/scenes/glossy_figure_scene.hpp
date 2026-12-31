// A glossy clothed figure with a normal map, seams, buckles and thin plates, for `jage specular-aa figure` and the tests.
// source: own, manual 15 "Specular anti-aliasing"
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// What the figure wears: the Lit material, a shader graph of the same maps, or the Lit material on a skinned mesh.
enum class GlossyWear : std::uint8_t { Material, Graph, Skinned };

// The figure stands six metres before the camera beside a flat glossy board that mirrors the sun into it; `folds` puts narrow leaning folds in its place.
struct GlossyFigure { ecs::Entity camera, sun, body, board; bool folds = false; };
[[nodiscard]] bool build_glossy_figure(Renderer& renderer, ecs::World& world, GlossyWear wear, bool folds, std::uint32_t width, std::uint32_t height, GlossyFigure& out, std::string& error);
// A pose, counted from 0: 7 degrees further about the figure's axis and a share of a pixel aside; the folds move aside alone.
void step_glossy_figure(ecs::World& world, const GlossyFigure& scene, std::uint32_t pose);

struct GlossyFigureRun {
    std::uint32_t width = 480, height = 720;  // the figure at the size a 1080-line view at 40 degrees gives it
    std::uint32_t poses = 6;
    GlossyWear wear = GlossyWear::Material;
    bool folds = false;                // the folds, whose normal passes the sun's mirror direction just past their edge, in place of the figure
    std::vector<std::string> choices;  // choices of `jage aa flight`; "+specular" sets aa.specular, "+quads" the shared quads of a player on Metal
    std::string out;                   // a directory for the frames of pose 1; empty: none
};

// Means over the poses. Levels are display levels, 0 to 255, over the pixels the figure covers.
struct GlossyFigureRow {
    std::string choice, refused;
    double error = 0;         // the difference to the mean of the 64 samples' light, clipped by the display after the mean
    double error_shown = 0;   // the difference to the mean of the 64 samples as the display clips them, one by one
    double dots = 0;          // pixels brighter than both neighbours along x or along y by 30 levels, and by 30 than the truth
    double brightness = 0;    // the mean luminance over the truth's
    double board_peak = 0;    // the board's brightest light over the truth's
};
// `truth_dots`: the pixels of the truth itself that stand 30 levels over their neighbours.
[[nodiscard]] bool measure_glossy_figure(rhi::Device& device, const GlossyFigureRun& run, std::vector<GlossyFigureRow>& rows, double& truth_dots, std::string& error);

// `jage specular-aa figure ...`: the arguments behind `figure`; the process's exit code.
[[nodiscard]] int glossy_figure_command(std::span<const std::string_view> args);

}  // namespace jage::renderer
