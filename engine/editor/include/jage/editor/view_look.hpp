#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "jage/core/json.hpp"

// The Scene view's own look (manual 14, "Light, effects and brightness"): the effects it draws and its brightness, kept with the preferences of the project.
namespace jage::editor {

class Session;

enum class ViewEffect : std::uint8_t { Sky, Clouds, Fog, Precipitation, Post, Particles, Motion };
struct ViewEffectInfo { std::string_view id, title; };
inline constexpr std::array<ViewEffectInfo, 7> kViewEffects{{
    {"sky", "Sky"}, {"clouds", "Clouds"}, {"fog", "Fog"}, {"precipitation", "Rain and Snow"}, {"post", "Post-Processing"}, {"particles", "Particles"},
    {"motion", "Moving Plants and Water"}}};

using ViewEffectSet = std::array<bool, kViewEffects.size()>;
inline constexpr ViewEffectSet kAllViewEffects{true, true, true, true, true, true, true};
inline constexpr ViewEffectSet kSkyAlone{true, false, false, false, false, false, false};

struct ViewLook {
    ViewEffectSet on = kAllViewEffects;
    ViewEffectSet chosen = kAllViewEffects;  // what the effects button brings back
    bool animate = true;                     // whether the view's clock runs with them
    bool fixed_brightness = false;
    bool kept = false;                       // the preferences hold it: a person's window, or a choice made
    [[nodiscard]] bool draws(ViewEffect e) const noexcept { return on[static_cast<std::size_t>(e)]; }
};
// A window's Scene view that was never set: the scene's light under its sky, no other effect, a brightness that stands.
[[nodiscard]] ViewLook first_view_look() noexcept;
// What Neutral light drew before each effect had a switch; `moving`: the view's clock ran.
[[nodiscard]] ViewLook neutral_view_look(bool moving) noexcept;

// How the neutral light stands (view.light), in degrees: turned around the up axis, counter-clockwise from above, and its key's height over the horizon.
struct NeutralLight {
    float turn = 0, height = 50;
    bool operator==(const NeutralLight&) const = default;
};
[[nodiscard]] float whole_turn(double degrees) noexcept;  // the same turn from 0 up to 360
inline constexpr bool neutral_height_ok(double degrees) noexcept { return degrees >= -90 && degrees <= 90; }

// What the view draws with, its camera's own exposure and post-processing choice (view.exposure) included.
[[nodiscard]] bool view_effect_on(const Session& s, ViewEffect e);
[[nodiscard]] bool view_effects_on(const Session& s);      // any besides the sky: the state of the effects button
[[nodiscard]] bool view_brightness_fixed(const Session& s);

[[nodiscard]] core::json::Value view_look_to_json(const ViewLook& look);
void view_look_from_json(ViewLook& look, const core::json::Value& v);

}  // namespace jage::editor
