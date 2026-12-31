// source: own, manual 15 "Specular anti-aliasing"

// The glossy field of the specular anti-aliasing (manual 15, "Specular anti-aliasing"), for `jage specular-aa`, the probe and the tests.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// Rows of glossy balls under one sun, ten pixels in radius at 180 lines, that drift by a share of a pixel a frame: the left half
// wears a Lit material, the right half a shader graph of the same values. Flat: cubes in their places, whose normals do not change.
struct SpecularAaScene {
    ecs::Entity camera, sun;
    std::vector<ecs::Entity> balls;
    std::vector<schema::Vec3> start;
    float pixel = 0;  // metres a pixel in the balls' plane
};
[[nodiscard]] bool build_specular_aa_scene(Renderer& renderer, ecs::World& world, bool flat, std::uint32_t height, SpecularAaScene& out, std::string& error);
// The balls' places at a frame, counted from 1: 0.37 of a pixel a frame along x, 0.21 along y.
void step_specular_aa_scene(ecs::World& world, const SpecularAaScene& scene, std::uint32_t frame);
// The frame's settings: one sample, no shadows, no post-processing, the filter as asked.
[[nodiscard]] RenderSettings specular_aa_settings(std::uint32_t width, std::uint32_t height, bool filter);

// Halves: 0 the Lit material, 1 the shader graph. Error: the mean difference in display levels to the frame drawn at `supersample`
// times the sides and averaged. Ripple: the mean over the pixels of the largest step between two frames that follow each other.
struct SpecularAaMeasure {
    double error_off[2] = {0, 0}, error_on[2] = {0, 0};
    double ripple_off[2] = {0, 0}, ripple_on[2] = {0, 0};
};
[[nodiscard]] bool measure_specular_aa(rhi::Device& device, std::uint32_t width, std::uint32_t height, std::uint32_t frames, std::uint32_t supersample, SpecularAaMeasure& out, std::string& error);

}  // namespace jage::renderer
