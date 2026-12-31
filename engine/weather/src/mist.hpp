// The mist's renderer (manual 38, "Mist"): the sky source fills the frame, the feature draws from it.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::weather::detail {

// What the mist draws from in a frame: the weather's fields and the light, sky and air the source worked out for it.
struct MistFrame {
    bool on = false;
    float strength = 0, density = 0, height = 0, start = 0, gather = 1, patches = 0, patch_size = 1, softness = 1;
    std::uint32_t seed = 1, steps = 96;
    float pace = 0.1f, layer_step = 0.16f;    // a step's length over its distance, and its share of the mist's height
    std::uint32_t froxels[2] = {160, 90};      // the volume's columns across and down
    double seconds = 0;
    double wind_path[2] = {0, 0};              // m the mean wind has gone in x and z
    float wind[2] = {0, 0};                    // m/s, now
    float sun_direction[3] = {0, 1, 0}, sun_irradiance[3] = {0, 0, 0};
    float ambient_top[3] = {0, 0, 0}, ambient_low[3] = {0, 0, 0};
    float air[4] = {0, 0, 0, 0}, air_heights[2] = {8000, 1200}, fog_layer[2] = {0, 150};
    std::uint64_t sky_view = 0;
    float sky_sun[3] = {0, 1, 0}, sky_horizon = 0;
    float table_ev100 = 15, ev100 = 15;        // the units of the light above, and those the march and its history hold
    std::uint32_t zone_count = 0;
    float zone_fog_base = 0;
    std::array<renderer::WeatherZoneGpu, renderer::kWeatherZones> zones{};
    std::array<std::array<float, 4>, renderer::kWeatherZones> zone_mist{};  // a zone's strength, patches and patch size
    std::vector<renderer::AirSource> sources;  // of every source in the world
    std::uint32_t resets = 0;
    bool waits = false;                        // the frame went without the mist, or without it over the water: a pipeline is on its way
};

// The mist's feature, and the volume its blended surfaces read.
class MistDraw : public renderer::RendererFeature {
public:
    virtual void retire_maps(std::uint32_t frame) = 0;
    // Before the frame's camera block is written: the volume's bindless index plus 1 where this frame's mist draws, else 0.
    [[nodiscard]] virtual std::uint32_t volume(renderer::Renderer& renderer) = 0;
    // The pipelines a frame needs, built now (the shader census).
    virtual void warm(rhi::Device& device, std::uint32_t samples) = 0;
};

inline constexpr std::string_view kMistFeatureName = "Weather Mist";
[[nodiscard]] std::unique_ptr<MistDraw> make_mist_feature(std::shared_ptr<MistFrame> frame);
[[nodiscard]] std::vector<shaders::CompileRequest> mist_stages(rhi::Device& device);

}  // namespace jage::weather::detail
