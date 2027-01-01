// The Scene view's effects and brightness (manual 14, "Light, effects and brightness"): their state, the preferences' form and the commands.
#include "jage/editor/view_look.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"

namespace jage::editor {
using core::json::Object;
using core::json::Value;

namespace {
constexpr std::size_t at(ViewEffect e) noexcept { return static_cast<std::size_t>(e); }
bool any_effect(const ViewEffectSet& on) noexcept { return std::any_of(on.begin() + 1, on.end(), [](bool b) { return b; }); }
bool moves(const ViewEffectSet& on) noexcept { return on[at(ViewEffect::Particles)] || on[at(ViewEffect::Motion)]; }

Value set_to_json(const ViewEffectSet& on) {
    Object o;
    for (std::size_t i = 0; i < on.size(); ++i) o.emplace_back(std::string(kViewEffects[i].id), Value(static_cast<bool>(on[i])));
    return Value(std::move(o));
}
void set_from_json(ViewEffectSet& on, const Value* v) {
    if (v == nullptr || v->type() != core::json::Type::Object) return;
    for (std::size_t i = 0; i < on.size(); ++i)
        if (const Value* x = v->find(kViewEffects[i].id); x != nullptr && x->type() == core::json::Type::Bool) on[i] = x->as_bool();
}
}  // namespace

ViewLook first_view_look() noexcept {
    ViewLook look;
    look.on = kSkyAlone;
    look.fixed_brightness = true;
    return look;
}

ViewLook neutral_view_look(bool moving) noexcept {
    ViewLook look;
    look.on = {};
    look.on[at(ViewEffect::Particles)] = look.on[at(ViewEffect::Motion)] = moving;
    look.fixed_brightness = true;
    return look;
}

float whole_turn(double degrees) noexcept {
    const double rest = std::fmod(degrees, 360.0);
    const auto out = static_cast<float>(rest < 0 ? rest + 360 : rest);
    return out < 360 ? out : 0;
}

bool view_effect_on(const Session& s, ViewEffect e) {
    if (e == ViewEffect::Post && s.camera.post != PostChoice::Scene) return s.camera.post == PostChoice::On;
    return s.view_look.draws(e);
}

namespace {
ViewEffectSet effects_now(const Session& s) {
    ViewEffectSet on = s.view_look.on;
    on[at(ViewEffect::Post)] = view_effect_on(s, ViewEffect::Post);
    return on;
}
}  // namespace

bool view_effects_on(const Session& s) { return any_effect(effects_now(s)); }

bool view_brightness_fixed(const Session& s) {
    return s.camera.exposure == ExposureChoice::Scene ? s.view_look.fixed_brightness : s.camera.exposure == ExposureChoice::Fixed;
}

Value view_look_to_json(const ViewLook& look) {
    return Value(Object{{"effects", set_to_json(look.on)}, {"chosen", set_to_json(look.chosen)}, {"animate", Value(look.animate)}, {"brightness", Value(look.fixed_brightness ? "fixed" : "game")}});
}

void view_look_from_json(ViewLook& look, const Value& v) {
    set_from_json(look.on, v.find("effects"));
    set_from_json(look.chosen, v.find("chosen"));
    if (const Value* a = v.find("animate"); a != nullptr && a->type() == core::json::Type::Bool) look.animate = a->as_bool();
    if (const Value* b = v.find("brightness"); b != nullptr && b->type() == core::json::Type::String) look.fixed_brightness = b->as_string() == "fixed";
}

namespace {
// Particles, plants and water need the view's time: it starts with the first of them and stands again with the last.
void follow_motion(Session& s, bool moved, bool runs) {
    const bool now = moves(s.view_look.on), animate = now && runs;
    if (now == moved || animate == s.view_animate) return;
    s.view_animate = animate;
    scene_view(s).clock().set_animate(animate);
}

CommandResult view_effects(Session& s, const CommandArgs& a) {
    ViewLook& look = s.view_look;
    std::size_t one = kViewEffects.size();
    if (const Value* named = a.get("effect")) {
        const std::string id = named->type() == core::json::Type::String ? named->as_string() : std::string();
        one = static_cast<std::size_t>(std::find_if(kViewEffects.begin(), kViewEffects.end(), [&](const ViewEffectInfo& e) { return e.id == id; }) - kViewEffects.begin());
        if (one == kViewEffects.size()) return CommandResult::fail("effect is sky, clouds, fog, precipitation, post, particles or motion");
    }
    const ViewEffectSet was = effects_now(s);
    const bool all = one == kViewEffects.size(), now = all ? any_effect(was) : was[one];
    bool next = now;
    if (std::string error; !asked_state(a, "on", now, next, error)) return CommandResult::fail(error);
    // `on` false takes the sky along, also where it is the only one left
    ViewEffectSet on = was;
    if (!all) on[one] = next;
    else if (!next && (now || a.get("on") != nullptr)) on = {};
    else if (next && !now) on = any_effect(look.chosen) ? look.chosen : kAllViewEffects;
    if (on != was) {
        const bool moved = moves(look.on);
        for (std::size_t i = 0; i < on.size(); ++i) if (on[i] != was[i]) look.on[i] = on[i];
        if (all && now) {
            look.chosen = was;
            if (moved) look.animate = s.view_animate;  // the button brings a still view back still
        } else if (any_effect(on)) {
            look.chosen = on;
        }
        look.kept = true;
        if (on[at(ViewEffect::Post)] != was[at(ViewEffect::Post)]) s.camera.post = PostChoice::Scene;
        follow_motion(s, moved, !all || look.animate);
        s.touch("tool");
    }
    return CommandResult::success(Value(Object{{"on", Value(view_effects_on(s))}, {"effects", set_to_json(effects_now(s))}, {"animate", Value(s.view_animate)},
                                               {"passes", Value(static_cast<std::int64_t>(scene_view(s).stats().passes))}}));
}

CommandResult view_brightness(Session& s, const CommandArgs& a) {
    const bool was = view_brightness_fixed(s);
    const std::string mode = a.str("mode");
    if (a.get("mode") != nullptr && mode != "fixed" && mode != "game") return CommandResult::fail("mode is fixed or game");
    const bool fixed = mode.empty() ? was != a.flag("toggle") : mode == "fixed";
    if (fixed != was) {
        s.view_look.fixed_brightness = fixed;
        s.view_look.kept = true;
        s.camera.exposure = ExposureChoice::Scene;
        s.touch("tool");
    }
    return CommandResult::success(Value(Object{{"mode", Value(fixed ? "fixed" : "game")}}));
}

constexpr CommandParam kEffects[] = {
    {"effect", "string", "sky, clouds, fog, precipitation (rain and snow), post, particles or motion (moving plants and water); without it the call is about all of them", false},
    {"on", "bool", "drawn or not; true without an effect brings the chosen set back", false},
    {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
constexpr CommandParam kBrightness[] = {{"mode", "string", "fixed (the scene camera's own exposure, never metered) or game (as the camera has it)", false},
                                        {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
}  // namespace

void link_view_look_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("view.effects", "Scene View Effects", "View", "", "the effects the Scene view draws, each for itself or all together: sky, clouds, fog, rain and snow, post-processing, particles, moving plants and water; the light on the scene stays, the Game view draws them all; answers what is on and the passes of the last frame; kept per project and user, never in the scene", kEffects, &view_effects, true, false, false, None);
JAGE_EDITOR_COMMAND("view.brightness", "Fixed Brightness", "View", "", "the Scene view's brightness: fixed for working, or the exposure of the scene's camera as in the game; kept per project and user, never in the scene", kBrightness, &view_brightness, true, false, false, None);
