// probe.capture: a Realtime reflection probe drawn again now (manual 14, "Capturing a reflection probe"); view.refresh_lighting: bounced light lit anew.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/reflection_probe_captures.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

bool realtime(const Value& probe) {
    const Value* type = probe.find("type");
    return type != nullptr && type->type() == Type::String && type->as_string() == "Realtime";
}

struct Shown { renderer::Renderer* renderer; const ecs::World* world; std::uint64_t entity; };

// The views that draw the probe, each with a cube of its own: the Scene view first, then the Game view.
std::vector<Shown> views_of(Session& s, scene::LocalId id) {
    std::vector<Shown> out;
    SceneView& v = scene_view(s);
    if (ecs::World* world = v.shown_world(); world != nullptr && v.renderer() != nullptr) {
        const std::vector<std::uint64_t> all = v.world_entities({&id, 1});  // the probe and what stands below it
        const auto top = std::ranges::find_if(all, [&](std::uint64_t e) { return !std::ranges::binary_search(all, ecs::parent_of(*world, ecs::Entity::from_id(e)).id()); });
        if (top != all.end()) out.push_back({v.renderer(), world, *top});
    }
    GameView& game = game_view(s);
    if (player::Host* host = game.host(); host != nullptr && host->renderer() != nullptr) {
        const ecs::World* world = game.current_world();
        const ecs::Entity e = s.playing() ? s.play_entity(id) : edit_mirror(s).entity(id);
        if (world != nullptr && e.valid() && world->alive(e)) out.push_back({host->renderer(), world, e.id()});
    }
    return out;
}

renderer::Renderer::ProbeCaptures captures_of(const std::vector<Shown>& views) {
    renderer::Renderer::ProbeCaptures all;
    for (const Shown& v : views) {
        const auto one = v.renderer->reflection_probe_captures(v.entity);
        all.captured_ns = std::max(all.captured_ns, one.captured_ns);
        all.capturing = all.capturing || one.capturing;
    }
    return all;
}

std::string local_time(std::int64_t wall) {
    char text[20];
    platform::format_local(wall, text);
    return text;
}

constexpr std::string_view kNeutral = "the Scene view's Neutral Light shows no reflections: view.light light=game captures it";

CommandResult probe_capture(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    const std::string given = a.str("id");
    const scene::LocalId id = given.empty() || given == "primary" ? s.primary() : scene::LocalId::parse(given);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail(given.empty() ? "nothing is selected" : "no entity " + given);
    const auto probe = e->components.find("ReflectionProbe");
    if (probe == e->components.end()) return CommandResult::fail(e->name + " has no ReflectionProbe");
    if (!realtime(probe->second)) return CommandResult::fail(e->name + " is no Realtime probe: a Baked one takes what probe bake wrote, a Custom one its cubemap");
    SceneView& v = scene_view(s);
    std::string error;
    if (a.flag("capture", true)) {
        const bool window = s.in_window();
        if (!window && !v.render_now(error)) return CommandResult::fail(error);
        const std::vector<Shown> views = views_of(s, id);
        if (views.empty()) return CommandResult::fail("no view has drawn " + e->name + " yet");
        for (const Shown& one : views) (void)one.renderer->render_reflection_probe(*one.world, one.entity);
        v.redraw();
        // without a window nobody draws the frames it takes
        for (int left = 32; !window && !s.view_neutral && left != 0 && v.renderer()->reflection_probe_captures(views.front().entity).capturing; --left) {
            v.redraw();
            if (!v.render_now(error)) return CommandResult::fail(error);
        }
    }
    const auto now = captures_of(views_of(s, id));
    Object o{{"id", Value(id.str())}, {"capturing", Value(now.capturing)}};
    o.emplace_back("captured_at", now.captured_ns != 0 ? Value(local_time(now.captured_ns)) : Value());
    if (now.capturing && s.view_neutral) o.emplace_back("waits_for", Value(std::string(kNeutral)));
    return CommandResult::success(Value(std::move(o)));
}

// The renderers of the Scene view and of the Game view, each with cells of its own, hear that the light changed.
CommandResult refresh_lighting(Session& s, const CommandArgs& a) {
    std::array<double, 6> box{};
    const Value *from = a.get("from"), *to = a.get("to");
    if ((from == nullptr) != (to == nullptr)) return CommandResult::fail("an area needs both corners, from and to");
    if (from != nullptr) {
        for (const Value* corner : {from, to}) if (corner->type() != Type::Array || corner->as_array().size() != 3 || !std::ranges::all_of(corner->as_array(), [](const Value& v) { return v.is_number() && std::isfinite(v.as_double()); })) return CommandResult::fail("from and to are three numbers each, in metres");
        for (std::size_t k = 0; k < 3; ++k) {
            const double p = from->as_array()[k].as_double(), q = to->as_array()[k].as_double();
            box[k] = std::min(p, q);
            box[k + 3] = std::max(p, q);
        }
    }
    std::uint64_t views = 0;
    player::Host* const host = game_view(s).host();
    renderer::Renderer* const drawing[] = {scene_view(s).renderer(), host != nullptr ? host->renderer() : nullptr};
    for (renderer::Renderer* r : drawing) {
        if (r == nullptr) continue;
        if (from != nullptr) r->refresh_lighting(box);
        else r->refresh_lighting();
        ++views;
    }
    if (views == 0) return CommandResult::fail("no view has drawn the scene yet");
    scene_view(s).redraw();
    return CommandResult::success(Value(Object{{"views", Value(views)}}));
}

bool capture_action(Session&, std::string_view entity, const Value& value, Value& out) {
    if (!realtime(value)) return false;
    out = Value(Object{{"id", Value(std::string(entity))}});
    return true;
}

template<class T>
bool trilight_action(Session&, std::string_view entity, const Value&, Value& out) {
    out = Value(Object{{"id", Value(entity)}, {"component", Value(schema::StructTraits<T>::name)}});
    return true;
}

template<class T>
CommandResult apply_trilight(Session& s, scene::LocalId id, const CommandArgs& a, Value value) {
    constexpr auto name = schema::StructTraits<T>::name;
    const auto* type = schema::find_type(name);
    if (!type) return CommandResult::fail("unknown component " + std::string(name));
    for (const auto* key : {"above", "sides", "below"}) {
        const auto* input = a.get(key);
        if (!input) continue;
        if (input->type() != Type::Array || (input->as_array().size() != 3 && input->as_array().size() != 4))
            return CommandResult::fail(std::string(key) + " needs a linear RGB or RGBA array");
        Value colour = *input;
        if (colour.as_array().size() == 3) colour.as_array().emplace_back(1);
        value.set(key, std::move(colour));
    }
    T v{};
    std::vector<schema::Issue> issues;
    if (!schema::from_json(*type, value, &v, issues)) return CommandResult::fail("invalid ambient colours or component fields");
    renderer::set_trilight(v, v.above, v.sides, v.below);
    for (const auto& coefficient : {v.c0, v.c1, v.c6, v.c8})
        if (!std::isfinite(coefficient.x) || !std::isfinite(coefficient.y) || !std::isfinite(coefficient.z))
            return CommandResult::fail("ambient colours exceed the linear RGB range");
    auto result = schema::to_json(*type, &v);
    const auto change = s.apply(scene::cmd_set_component(id, name, result));
    if (!change.ok) return CommandResult::fail(change.reason);
    return CommandResult::success(std::move(result));
}

CommandResult ambient_trilight(Session& s, const CommandArgs& a) {
    if (!s.active()) return CommandResult::fail("no active scene");
    const auto given = a.str("id");
    const auto id = given.empty() || given == "primary" ? s.primary() : scene::LocalId::parse(given);
    const auto* e = s.active()->doc->find(id);
    if (!e) return CommandResult::fail("select an entity with AmbientVolume or RendererAmbient");
    auto name = a.str("component");
    if (name.empty()) {
        const bool volume = e->components.contains("AmbientVolume");
        if (volume && e->components.contains("RendererAmbient")) return CommandResult::fail("choose component AmbientVolume or RendererAmbient");
        name = volume ? "AmbientVolume" : "RendererAmbient";
    }
    if (name != "AmbientVolume" && name != "RendererAmbient") return CommandResult::fail("choose component AmbientVolume or RendererAmbient");
    const auto it = e->components.find(name);
    if (it == e->components.end()) return CommandResult::fail(e->name + " has no " + name);
    if (name == "AmbientVolume") return apply_trilight<renderer::AmbientVolume>(s, id, a, it->second);
    return apply_trilight<renderer::RendererAmbient>(s, id, a, it->second);
}

constexpr CommandParam kTrilight[] = {
    {"id", "string", "Local entity id, or the primary selection when omitted."},
    {"component", "string", "AmbientVolume or RendererAmbient. Required when both are present."},
    {"above", "array", "Linear RGB or RGBA sky colour. Omit to use Above on the component."},
    {"sides", "array", "Linear RGB or RGBA horizon colour. Omit to use Sides on the component."},
    {"below", "array", "Linear RGB or RGBA ground colour. Omit to use Below on the component."},
};

constexpr CommandParam kRefresh[] = {{"from", "array", "one corner of the area the light changed in, [x, y, z] in metres; without an area the whole scene", false},
                                     {"to", "array", "the corner across from it", false}};
constexpr CommandParam kCapture[] = {{"id", "string", "local id of the probe ('primary' or none: the selection's primary)", false},
                                     {"capture", "bool", "false only reads when it was last captured (default true)", false}};
}  // namespace

std::string reflection_probe_line(Session& s, std::string_view id) {
    const auto now = captures_of(views_of(s, scene::LocalId::parse(id)));
    if (now.capturing) return s.view_neutral ? "Waits: Neutral Light shows no reflections" : "Capturing";
    return now.captured_ns != 0 ? "Last captured " + local_time(now.captured_ns).substr(11) : "Not captured yet";
}

void refresh_reflection_probe_line(Session& s, ui::Element& root) {
    ui::Element* line = root.find("inspector-probe-captured");
    if (line == nullptr) return;
    if (const std::string text = reflection_probe_line(s, line->attribute("data-entity")); line->text() != text) line->set_text(text);
}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("ambient.trilight", "Apply Trilight", "Scene", "", "Fill the nine local ambient coefficients from Above, Sides and Below in one undo step.", kTrilight, &ambient_trilight, true, true, true, None);
JAGE_EDITOR_INSPECTOR_ACTION("AmbientVolume", "volume-trilight", "Apply Trilight", "ambient.trilight", &trilight_action<jage::renderer::AmbientVolume>);
JAGE_EDITOR_INSPECTOR_ACTION("RendererAmbient", "renderer-trilight", "Apply Trilight", "ambient.trilight", &trilight_action<jage::renderer::RendererAmbient>);
JAGE_EDITOR_COMMAND("probe.capture", "Capture Reflection Probe", "Scene", "", "draws a Realtime reflection probe again with what stands around it now, one cube a frame, and answers when it was last captured", kCapture, &probe_capture, true, true, false, None);
JAGE_EDITOR_COMMAND("view.refresh_lighting", "Refresh Lighting", "View", "", "says that the light changed at once, everywhere or in an area: the bounced light there is made anew first, in the Scene view and the Game view; C# Application.RefreshLighting", kRefresh, &refresh_lighting, true, true, false, None);
JAGE_EDITOR_INSPECTOR_ACTION("ReflectionProbe", "probe-capture", "Capture", "probe.capture", &capture_action);
