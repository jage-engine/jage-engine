#pragma once

#include "jage/weather/weather.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::weather {

struct RegionProfileTag { static constexpr std::string_view name = "volume-profile"; };

// The polygon joins the control points of the entity's closed, straight Spline in world XZ.
struct EnvironmentRegion {
    float blend = 32;
    std::int32_t priority = 0;
    float min_y = 0, max_y = 0;
    float time_of_day = 10, sun_azimuth = 0, sun_peak_elevation = 55;
    float turbidity = 1, rayleigh = 1, ozone = 1;
    Color aerosol_tint{1, 1, 1, 1};
    float cloud_coverage = 0.2f, cloud_density = 0.4f, fog_density = 0.00015f;
    float fog_layer_density = 0, fog_layer_height = 150;
    bool fog_layer_at_viewer = false;
    float sun_light_scale = 1, ambient_scale = 1, shadow_scale = 1;
    Color sun_tint{1, 1, 1, 1};
    float exposure = 0;
    schema::AssetRef<RegionProfileTag> profile{};
    float cloud_altitude = -1, cloud_terrain = -1, cloud_peaks = -1;  // below 0: the weather's
};

struct RegionLayer {
    ecs::Entity entity;
    EnvironmentRegion look;
    double weight = 0;
};

struct RegionBlend {
    std::vector<RegionLayer> layers;
    double coverage = 0;
    float viewer_height = 0;
    bool present = false;
    bool stepped = false;  // the viewer's height in eighths of the low fog's scale height
    float ambient_scale = 1, shadow_scale = 1, exposure = 0;
    Color sun_tint{1, 1, 1, 1};
    // The shares in steps of 1/kTransitionSteps, for what rebuilds from the environment.
    [[nodiscard]] RegionBlend quantized() const;
    void apply(Sky& sky) const;
    void apply(ResolvedWeather& weather) const;
};

[[nodiscard]] bool has_regions(ecs::World& world);
[[nodiscard]] bool valid_polygon(std::span<const Vec3> points);
[[nodiscard]] RegionBlend regions_at(ecs::World& world, Vec3 position);

}  // namespace jage::weather

JAGE_SCHEMA_TRAITS_NAMED(jage::weather::EnvironmentRegion, "EnvironmentRegion");
JAGE_FP_STRICT_END
