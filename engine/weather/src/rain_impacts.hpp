#pragma once
#include <cstdint>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/render.hpp"

// Where the rain ends (manual 38, "Rain impacts"): points of the map from above that splash, leave decals and fire the artist's effect.
namespace jage::weather {

struct ImpactInput {
    const renderer::OverheadDepths* depths = nullptr;  // the newest map on the CPU; without one nothing hits
    const CloudSky* sky = nullptr;      // the rain at a place
    float amount = 0;                  // the most rain around the camera, 0 to 1
    renderer::WaterWeatherTier tier = renderer::WaterWeatherTier::High;
    bool decals = true;
    double seconds = 0;                // end of the interval to pick
    double picture = 0;                // splash age and expiry
    RenderClock clock{0, 60};
    schema::Vec3d flat_origin{};       // a Flat world's origin, from the frame's places to the zones'
    double eye[3] = {0, 0, 0};         // the world camera
    float yaw = 0, pitch = 0, half_fov = 0.8f;  // radians: its heading (right of -z), its pitch, half its horizontal field of view
    schema::EntityRef effect{};        // Weather.rain_impact_effect
};

class RainImpacts {
public:
    // An impact whose built-in splash is in the air.
    struct Splash { double position[3] = {0, 0, 0}; Vec3 normal{0, 1, 0}; double born = 0; std::uint32_t seed = 0; bool water = false; };
    void update(ecs::World& world, const ImpactInput& in, RainWaterQuery water);
    void stop() noexcept;  // no rain or the switch off: the splashes go, the decals fade by themselves
    [[nodiscard]] const std::vector<Splash>& splashes() const noexcept JAGE_LIFETIMEBOUND { return splashes_; }
    [[nodiscard]] const std::vector<RainImpact>& frame() const noexcept JAGE_LIFETIMEBOUND { return frame_; }
    float reach = 0;  // metres around the camera
    float rate = 0;   // impacts a second
    std::uint32_t on_water = 0, decals = 0;  // of the last frame
    std::uint64_t total = 0, decals_total = 0;
    double cpu_ms = 0;
private:
    struct Aim { std::uint32_t texel[2] = {0, 0}; std::uint32_t seed = 0; bool open = false, surface = false; };
    bool pick(const ImpactInput& in, RainImpact& hit, Aim& aim);
    void leave_decal(ecs::World& world, const ImpactInput& in, RainImpact& hit, std::uint32_t seed);
    std::vector<Splash> splashes_;
    std::vector<RainImpact> frame_;
    std::vector<Aim> aims_;
    std::vector<double> decal_ends_;  // when each of its decals is gone
    double last_ = -1, carry_ = 0, decal_carry_ = 0;
    double eye_[3] = {0, 0, 0};
    float yaw_ = 0;
    bool fresh_ = true;  // a rain just seen: its first frame gets the splashes of the time before
    std::uint32_t serial_ = 0;
    std::uint64_t world_ = 0, vfx_updates_ = 0;
};

}  // namespace jage::weather
