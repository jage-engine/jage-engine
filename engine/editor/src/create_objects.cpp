// object.create: shapes, lights, cameras and empty objects where the Scene view looks, as one undo step.
#include "jage/editor/create_objects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <numbers>

#include "brush_box.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "scene_2d_overlay.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr CreateKind kKinds[] = {
    {"empty", "Empty", ""},
    {"cube", "Cube", "Shapes"}, {"sphere", "Sphere", "Shapes"}, {"cylinder", "Cylinder", "Shapes"}, {"cone", "Cone", "Shapes"}, {"wedge", "Wedge", "Shapes"}, {"stairs", "Stairs", "Shapes"}, {"plane", "Plane", "Shapes"},
    {"point-light", "Point Light", "Lights"}, {"spot-light", "Spot Light", "Lights"}, {"directional-light", "Directional Light", "Lights"},
    {"camera", "Camera", "Cameras"},
    {"hardware-station", "Hardware Station", "Cameras"},
    {"audio-source", "Audio Source", "Sound"},
    {"volume", "Post-Processing Volume", "Look"}, {"reflection-probe", "Reflection Probe", "Look"}, {"decal", "Decal", "Look"},
    {"terrain", "Terrain", "World"}, {"text", "3D Text", "World"}, {"label", "World Label", "World"}, {"panel", "World Panel", "World"},
    {"sprite", "Sprite", "2D"}, {"tile-layer", "Tile Layer", "2D"},
    {"point-light-2d", "2D Point Light", "2D"}, {"spot-light-2d", "2D Spot Light", "2D"}, {"directional-light-2d", "2D Directional Light", "2D"},
    {"shadow-outline", "Shadow Outline", "2D"}, {"camera-2d", "2D Camera", "2D"}, {"parallax-layer", "Parallax Layer", "2D"},
    {"sprite-mask", "Sprite Mask", "2D"}, {"sorting-group", "Sorting Group", "2D"},
    {"box-body-2d", "Box Body", "2D"}, {"circle-body-2d", "Circle Body", "2D"}, {"capsule-body-2d", "Capsule Body", "2D"}, {"character-2d", "2D Character", "2D"},
};

struct Shape { std::string_view kind, brush; double size[3]; double y; };  // y: the brush's height in its combine
constexpr Shape kShapes[] = {
    {"cube", "Box", {1, 1, 1}, 0}, {"sphere", "Sphere", {1, 1, 1}, 0}, {"cylinder", "Cylinder", {1, 1, 1}, 0}, {"cone", "Cone", {1, 1, 1}, 0},
    {"wedge", "Wedge", {1, 1, 1}, 0}, {"stairs", "Stairs", {1, 1, 2}, 0}, {"plane", "Box", {10, 0.1, 10}, -0.05},
};

Value vec(std::initializer_list<double> v) { Array a; for (const double d : v) a.emplace_back(d); return Value(std::move(a)); }
scene::Command component(scene::LocalId id, std::string_view type, Object fields) { return scene::cmd_set_component(id, type, Value(std::move(fields))); }
double cents(double v) { return std::round(v * 100) / 100; }
// the first free name: Cube, Cube 2, Cube 3 ...
std::string free_name(const scene::Document& d, std::string_view title) {
    std::string name(title);
    for (int n = 2; d.find_name(name) != nullptr; ++n) name = std::string(title) + " " + std::to_string(n);
    return name;
}
scene::LocalId id_of(const CommandArgs& a, std::string_view key, scene::LocalId fallback) { const std::string v = a.str(key); return v.empty() ? fallback : scene::LocalId::parse(v); }
std::uint64_t stable_of(const CommandArgs& a, std::string_view key) { const std::string v = a.str(key); return v.empty() ? scene::random_stable_id() : std::strtoull(v.c_str(), nullptr, 16); }
std::string hex(std::uint64_t v) { char b[17]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }

// A file made for the object by the command that makes such files; called as a function, since the object's own record makes it again.
CommandResult object_create(Session& s, const CommandArgs& a);
// The file a volume or a decal is made with, then the object that names it, as one step.
CommandResult create_with_file(Session& s, const CommandArgs& a, bool decal) {
    struct Making { CommandPart file; std::string scene; std::optional<std::size_t> mark; };
    const auto m = std::make_shared<Making>();
    m->scene = s.active()->name;
    return in_steps(s, a, [m, a, decal](Session& to) -> std::optional<CommandResult> {
        if (!m->mark) m->mark = to.undo_mark();
        Object params;
        if (decal) params.emplace_back("shader", Value("Decal"));
        if (!a.str("file").empty()) params.emplace_back("name", Value(a.str("file")));
        const std::optional<CommandResult> made = m->file.run(to, decal ? "material.new" : "volume.new", Value(std::move(params)));
        if (!made) return std::nullopt;
        if (!made->ok) return CommandResult::fail(made->error);
        const Value* const id = made->value.find("id");
        if (id == nullptr || id->as_string().empty()) return CommandResult::fail("the project did not list the new file");
        if (to.active() == nullptr || to.active()->name != m->scene) return CommandResult::fail(m->scene + " is no longer the active scene; the new file stays in the project");
        CommandArgs named = a;
        if (named.params.type() != core::json::Type::Object) named.params = Value(Object{});
        named.params.set("asset", *id);
        const bool alone = to.undo_mark() == *m->mark + 1;  // nobody edited meanwhile
        CommandResult r = object_create(to, named);
        if (!r.ok) {
            if (alone && to.undo_mark() == *m->mark + 1) (void)to.undo();  // the file made for it goes too
            return r;
        }
        if (alone) to.join_undo(*m->mark);
        (void)r.resolved.erase("asset");
        r.resolved.set("file", *made->value.find("name"));
        return r;
    });
}

CommandResult object_create(Session& s, const CommandArgs& a) {
    const std::string kind = a.str("kind", "empty");
    const CreateKind* chosen = nullptr;
    for (const CreateKind& k : kKinds) if (k.id == kind) chosen = &k;
    if (chosen == nullptr) {
        std::string names;
        for (const CreateKind& k : kKinds) names += (names.empty() ? "" : ", ") + std::string(k.id);
        return CommandResult::fail("no kind " + kind + " (" + names + ")");
    }
    if (std::string why = create_refusal(s, kind); !why.empty()) return CommandResult::fail(std::move(why));
    const std::size_t mark = s.undo_mark();
    const scene::Document& d = *s.active()->doc;
    const std::string name = a.str("name").empty() ? free_name(d, chosen->title == "Empty" ? "Entity" : chosen->title) : a.str("name");
    // where the view looks: the point its camera orbits; in 2D mode, the middle of the flat view at z = 0
    float right[3], up[3], forward[3];
    camera_axes(s.camera, right, up, forward);
    const double eye[3] = {static_cast<double>(s.camera.x), static_cast<double>(s.camera.y), static_cast<double>(s.camera.z)};
    const double ahead = chosen->group == "Cameras" ? 0.0 : static_cast<double>(s.camera.focus);
    double at[3];
    if (s.camera.mode_2d) {
        if (s.snap.pixel || s.snap.cell) {
            at[0] = eye[0];
            at[1] = eye[1];
            snap_point_2d(s, at[0], at[1]);
        } else {
            at[0] = cents(eye[0]);
            at[1] = cents(eye[1]);
        }
        at[2] = kind == "camera-2d" ? 10.0 : 0.0;
    } else {
        for (int i = 0; i < 3; ++i) at[i] = cents(eye[i] + static_cast<double>(forward[i]) * ahead);
    }
    if (const Value* p = a.get("position"); p != nullptr) {
        if (p->type() != core::json::Type::Array || p->as_array().size() != 3) return CommandResult::fail("position is [x, y, z]");
        for (std::size_t i = 0; i < 3; ++i) { if (!p->as_array()[i].is_number()) return CommandResult::fail("position is [x, y, z]"); at[i] = p->as_array()[i].as_double(); }
    }
    Value rotation = vec({0, 0, 0, 1});
    const scene::LocalId id = id_of(a, "id", d.next_id());
    const std::uint64_t stable = stable_of(a, "stable");
    std::vector<scene::Command> steps;
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("parent"));
    scene::Command made = scene::cmd_create(name, parent, 0xFFFFFFFFu, id);
    made.stable = stable;
    steps.push_back(std::move(made));
    Object resolved{{"kind", Value(kind)}, {"name", Value(name)}, {"position", vec({at[0], at[1], at[2]})}, {"id", Value(id.str())}, {"stable", Value(hex(stable))}};
    if (!a.str("parent").empty()) resolved.emplace_back("parent", Value(a.str("parent")));
    const double ev = scene_ev100(s);
    if (chosen->group == "Lights") {
        Object light{{"kind", Value(kind == "point-light" ? "Point" : kind == "spot-light" ? "Spot" : "Directional")}};
        // lux at noon for the sun (0.8 of white), candela for a lamp
        light.emplace_back("intensity", Value(kind == "directional-light" ? visible_intensity(ev) / 4 * 0.8 : visible_intensity(ev)));
        if (kind != "directional-light") light.emplace_back("unit", Value("Candela"));
        if (const Value* i = a.get("intensity"); i != nullptr && i->is_number()) light[1].second = *i;
        resolved.emplace_back("intensity", light[1].second);
        steps.push_back(component(id, "Light", std::move(light)));
        if (kind == "spot-light") rotation = vec({-std::numbers::sqrt2 / 2, 0, 0, std::numbers::sqrt2 / 2});  // down
        if (kind == "directional-light") rotation = vec({-0.3535534, 0.3535534, 0.1464466, 0.8535534});
    } else if (chosen->group == "Cameras") {
        if (kind == "hardware-station") {
            std::int64_t order = 0;
            for (const scene::LocalId e : d.all()) {
                const auto& components = d.find(e)->components;
                const auto it = components.find("JageHardwareStation");
                if (it == components.end()) continue;
                const Value* index = it->second.find("order");
                if (index && index->as_int() >= 0xFFFFFFFFLL) return CommandResult::fail("No free station order after the last station");
                order = std::max(order, (index != nullptr ? index->as_int() : 0) + 1);
            }
            steps.push_back(component(id, "JageHardwareStation", Object{{"order", Value(order)}}));
        } else {
            bool main = true;
            for (const scene::LocalId e : d.all())
                if (const auto& c = d.find(e)->components; c.contains("Camera")) if (const Value* m = c.find("Camera")->second.find("main"); m != nullptr && m->as_bool()) main = false;
            steps.push_back(component(id, "Camera", Object{{"fov", Value(50.0)}, {"main", Value(main)}, {"ev100", Value(ev)}}));
        }
        // yaw about the vertical, then pitch, as the view's camera turns
        const double y = -static_cast<double>(s.camera.yaw) / 2, p = static_cast<double>(s.camera.pitch) / 2;
        rotation = vec({std::cos(y) * std::sin(p), std::sin(y) * std::cos(p), -std::sin(y) * std::sin(p), std::cos(y) * std::cos(p)});
    } else if (kind == "panel") {
        steps.push_back(component(id, "WorldPanel", Object{}));
    } else if (kind == "label") {
        steps.push_back(component(id, "WorldLabel", Object{{"text", Value("Label")}}));
    } else if (kind == "text") {
        steps.push_back(component(id, "WorldText", Object{{"text", Value("Text")}}));
    } else if (kind == "audio-source") {
        steps.push_back(component(id, "AudioSource", Object{{"spatial_blend", Value(1.0)}}));
    } else if (kind == "reflection-probe") {
        steps.push_back(component(id, "ReflectionProbe", Object{{"type", Value("Realtime")}, {"refresh_mode", Value("OnAwake")}, {"box_projection", Value(true)}}));  // captured by itself, without a bake
    } else if (kind == "volume" || kind == "decal") {
        const bool decal = kind == "decal";
        const std::string asset = a.str("asset");
        if (asset.empty()) return create_with_file(s, a, decal);
        resolved.emplace_back("asset", Value(asset));
        if (decal) {
            steps.push_back(component(id, "DecalProjector", Object{{"material", Value(asset)}, {"pivot", vec({0, 0, 0})}}));
            rotation = vec({-std::numbers::sqrt2 / 2, 0, 0, std::numbers::sqrt2 / 2});  // down, half a metre to each side of the ground
        } else {
            steps.push_back(component(id, "Volume", Object{{"profile", Value(asset)}}));
        }
    } else if (chosen->group == "2D") {
        if (kind == "sprite") {
            steps.push_back(component(id, "SpriteRenderer", Object{}));
        } else if (kind == "tile-layer") {
            steps.push_back(component(id, "TileLayer2D", Object{{"cell_size", Value(1.0)}, {"radius", Value(2)}}));
        } else if (kind == "point-light-2d" || kind == "spot-light-2d" || kind == "directional-light-2d") {
            const bool spot = kind == "spot-light-2d", dir = kind == "directional-light-2d";
            Object light{{"kind", Value(spot ? "Spot" : dir ? "Directional" : "Point")},
                         {"color", vec({1, 1, 1, 1})},
                         {"intensity", Value(1.0)},
                         {"range", Value(dir ? 20.0 : 6.0)},
                         {"height", Value(1.0)},
                         {"shadows", Value(true)}};
            if (spot) {
                light.emplace_back("direction", vec({0, -1}));
                light.emplace_back("cone", Value(60.0));
            } else if (dir) {
                light.emplace_back("direction", vec({0.5, -0.8660254}));
            }
            if (const Value* i = a.get("intensity"); i != nullptr && i->is_number()) light[2].second = *i;
            resolved.emplace_back("intensity", light[2].second);
            steps.push_back(component(id, "Light2D", std::move(light)));
        } else if (kind == "shadow-outline") {
            steps.push_back(component(id, "Occluder2D", Object{{"a", vec({-0.5, 0.0})}, {"b", vec({0.5, 0.0})}}));
        } else if (kind == "camera-2d") {
            bool main = true;
            for (const scene::LocalId e : d.all())
                if (const auto& c = d.find(e)->components; c.contains("Camera")) if (const Value* m = c.find("Camera")->second.find("main"); m != nullptr && m->as_bool()) main = false;
            steps.push_back(component(id, "Camera", Object{
                {"orthographic", Value(true)}, {"ortho_size", Value(5.0)}, {"near_plane", Value(0.1)}, {"far_plane", Value(100.0)},
                {"main", Value(main)}, {"clear_flags", Value("SolidColor")}, {"clear_color", vec({0.015, 0.026, 0.055, 1.0})},
                {"exposure_mode", Value("Fixed")}, {"ev100", Value(15.0)}, {"post_processing", Value(false)}, {"occlusion_culling", Value(false)},
            }));
            steps.push_back(component(id, "Camera2D", Object{
                {"reference_width", Value(640)}, {"reference_height", Value(360)}, {"pixels_per_unit", Value(16.0)},
                {"integer_scale", Value(true)}, {"pixel_snap", Value(true)},
            }));
        } else if (kind == "parallax-layer") {
            steps.push_back(component(id, "Parallax2D", Object{{"factor", vec({0.5, 0.5})}, {"origin", vec({0.0, 0.0})}}));
        } else if (kind == "sprite-mask") {
            steps.push_back(component(id, "SpriteMask", Object{{"alpha_cutoff", Value(0.5)}}));
        } else if (kind == "sorting-group") {
            steps.push_back(component(id, "SortingGroup", Object{{"sorting_layer", Value(0)}, {"order_in_layer", Value(0)}}));
        } else if (kind == "box-body-2d" || kind == "circle-body-2d" || kind == "capsule-body-2d") {
            steps.push_back(component(id, "Body2D", Object{}));
            steps.push_back(component(id, "RigidBody", Object{{"motion", Value("Dynamic")}}));
            const char* shape = kind == "circle-body-2d" ? "Sphere" : kind == "capsule-body-2d" ? "Capsule" : "Box";
            Value size = kind == "capsule-body-2d" ? vec({0.5, 1.0, 0.5}) : vec({1.0, 1.0, 1.0});
            steps.push_back(component(id, "Collider", Object{{"shape", Value(shape)}, {"size", std::move(size)}}));
        } else if (kind == "character-2d") {
            steps.push_back(component(id, "Body2D", Object{}));
            steps.push_back(component(id, "CharacterMotor", Object{}));
        }
    } else if (chosen->group == "Shapes") {
        for (const Shape& shape : kShapes) {
            if (shape.kind != kind) continue;
            steps.push_back(component(id, "CsgCombine", Object{{"collider", Value("Exact")}}));
            // a part of another greybox has none: the root's result is the solid one
            if (!greybox_part_of(d.find(parent))) steps.push_back(component(id, "Collider", Object{{"shape", Value("Csg")}}));
            const scene::LocalId brush = id_of(a, "brush", scene::LocalId{id.value + 1});
            const std::uint64_t brush_stable = stable_of(a, "brush_stable");
            scene::Command child = scene::cmd_create(shape.brush, id, 0xFFFFFFFFu, brush);
            child.stable = brush_stable;
            steps.push_back(std::move(child));
            steps.push_back(component(brush, "CsgBrush", Object{{"shape", Value(std::string(shape.brush))}, {"size", vec({shape.size[0], shape.size[1], shape.size[2]})}, {"segments", Value(kind == "sphere" ? 24 : 32)}}));
            steps.push_back(component(brush, "Transform", Object{{"position", vec({0, shape.y, 0})}}));
            resolved.emplace_back("brush", Value(brush.str()));
            resolved.emplace_back("brush_stable", Value(hex(brush_stable)));
        }
    }
    steps.push_back(component(id, "Transform", Object{{"position", vec({at[0], at[1], at[2]})}, {"rotation", std::move(rotation)}}));
    const scene::Result r = s.apply_selecting(scene::cmd_batch(std::move(steps)));
    if (!r.ok) return CommandResult::fail(r.reason);
    s.select({r.created}, r.created);
    s.join_undo(mark);
    CommandResult out = CommandResult::success(Value(Object{{"created", Value(r.created.str())}, {"name", Value(name)}}));
    out.resolved = Value(std::move(resolved));  // a replay makes the same object
    return out;
}

CommandResult world_list(Session& session, const CommandArgs&) {
    const auto* open = session.active();
    if (!open || !open->doc) return CommandResult::fail("Open the scene to list its signs, panels and labels.");
    Array rows;
    for (const auto id : open->doc->all()) {
        const auto* e = open->doc->find(id);
        for (const auto& [key, value] : e->components) if (key == "WorldLabel" || key == "WorldText" || key == "WorldPanel")
            rows.emplace_back(Object{{"id", Value(id.str())}, {"name", Value(e->name)}, {"component", Value(key)}, {"fields", value}});
    }
    return CommandResult::success(Value(std::move(rows)));
}

constexpr CommandParam kWorldPick[] = {
    {"x", "number", "pixel from the left of the Scene view", true},
    {"y", "number", "pixel from the top of the Scene view", true}
};

CommandResult world_pick(Session& session, const CommandArgs& args) {
    auto& view = scene_view(session);
    std::string error;
    if (!view.frame_camera() && !view.render_now(error)) return CommandResult::fail(error);
    auto* world = view.shown_world();
    if (!world || !view.frame_camera()) return CommandResult::fail("Open a scene and draw its Scene view first.");
    const schema::Vec2 at{static_cast<float>(args.num("x")), static_cast<float>(args.num("y"))};
    auto result = scripting::bindings::ui_world_pick(*world, *view.frame_camera(), view.width(), view.height(), at);
    const auto id = std::strtoull(result.find("entity")->as_string().c_str(), nullptr, 10);
    if (id) result.set("id", Value(view.owner_of(id).str()));
    return CommandResult::success(std::move(result));
}

CommandResult world_stats(Session& session, const CommandArgs&) {
    return CommandResult::success(scripting::bindings::ui_world_stats(session.world()));
}

constexpr CommandParam kCreate[] = {
    {"kind", "string", "empty (the default), cube, sphere, cylinder, cone, wedge, stairs, plane, point-light, spot-light, directional-light, camera, hardware-station, text (3D Text), label (World Label), panel (World Panel), audio-source, volume (with a new profile), reflection-probe, decal (with a new material), sprite, tile-layer, point-light-2d, spot-light-2d, directional-light-2d, shadow-outline, camera-2d, parallax-layer, sprite-mask, sorting-group, box-body-2d, circle-body-2d, capsule-body-2d or character-2d", false},
    {"name", "string", "entity name (the kind's, numbered when taken)", false}, {"parent", "string", "parent local id", false},
    {"position", "array", "[x, y, z] in the parent's frame (where the Scene view looks; a camera takes the view's own place)", false},
    {"asset", "string", "the id of the profile of a volume or the material of a decal (default: a new file)", false},
    {"file", "string", "a volume or a decal: the new profile's or material's name (a replay passes the logged one)", false},
    {"intensity", "number", "a light's intensity: candela, a directional light lux (bright at the scene's exposure)", false},
    {"id", "string", "the local id to use (a replay passes the logged one)", false}, {"stable", "string", "the stable id to use, 16 hex digits (a replay passes the logged one)", false},
    {"brush", "string", "a shape's brush: the local id to use (a replay passes the logged one)", false}, {"brush_stable", "string", "a shape's brush: the stable id to use (a replay passes the logged one)", false}};
}  // namespace

std::span<const CreateKind> create_kinds() noexcept { return kKinds; }

std::string create_refusal(Session& s, std::string_view kind) {
    if (kind == "terrain") return "terrain is part of a streamed world: open one with File > Open Streamed World";
    if (s.playing() && (kind == "volume" || kind == "decal")) return "it writes a file: stop the game first";
    return {};
}

double visible_intensity(double ev100) noexcept {
    const double candela = 4 * std::numbers::pi * renderer::max_luminance(ev100);  // the illuminance of a white surface at white, 2 m away
    const double digit = std::pow(10.0, std::floor(std::log10(candela)));
    return std::round(candela / digit) * digit;
}

double scene_ev100(Session& s) {
    const OpenDocument* d = s.active();
    if (d == nullptr) return renderer::kReferenceEv100;
    double ev = renderer::kReferenceEv100;
    std::int64_t best = 0;
    bool found = false;
    for (const scene::LocalId id : d->doc->all()) {
        const scene::Entity* e = d->doc->find(id);
        const auto it = e->components.find("Camera");
        if (it == e->components.end()) continue;
        const auto number = [&](const char* key, double fallback) { const Value* v = it->second.find(key); return v != nullptr && v->is_number() ? v->as_double() : fallback; };
        const auto priority = static_cast<std::int64_t>(number("priority", 0));
        if (found && priority <= best) continue;
        found = true;
        best = priority;
        const Value* mode = it->second.find("exposure_mode");
        ev = mode != nullptr && mode->type() == core::json::Type::String && mode->as_string() == "Physical" ? renderer::ev100_from_settings(number("aperture", 16), number("shutter", 0.008), number("iso", 100)) : number("ev100", renderer::kReferenceEv100);
    }
    return ev;
}

void link_create_editor_commands() noexcept {}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("object.create", "Create Object", "Entity", "Cmd+Shift+E", "creates a shape, 3D text, a world panel, a world label, a light, a camera, a hardware station or an empty object with a Transform where the Scene view looks, and selects it", jage::editor::kCreate, &jage::editor::object_create, true, true, true, None);
JAGE_EDITOR_COMMAND("ui.world.list", "List World UI", "Entity", "", "lists the signs, panels and labels of the open scene with their fields", {}, &jage::editor::world_list, true, true, false, None);
JAGE_EDITOR_COMMAND("ui.world.pick", "Pick World Panel", "Entity", "", "finds the panel and element at a Scene view pixel, including a blocking collider", jage::editor::kWorldPick, &jage::editor::world_pick, false, false, false, None);
JAGE_EDITOR_COMMAND("ui.world.stats", "World UI Counts", "Entity", "", "counts world panels, texture bytes, labels and rays in the last play frame", {}, &jage::editor::world_stats, false, false, false, None);
