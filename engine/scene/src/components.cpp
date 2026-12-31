#include "jage/scene/components.hpp"

#include <mutex>
#include <unordered_map>
#include <vector>
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

// the schema macros specialise jage::schema traits, so they live at global scope on aliases
using Transform = jage::scene::Transform;
using AffineTransform = jage::scene::AffineTransform;
using WorldSpace = jage::scene::WorldSpace;
using WorldPosition = jage::scene::WorldPosition;
using WorldSpaceConfig = jage::scene::WorldSpaceConfig;
using Enabled = jage::scene::Enabled;
using RngStream = jage::scene::RngStream;
using SceneOwner = jage::scene::SceneOwner;
using PrefabTemplate = jage::scene::PrefabTemplate;
using EntityName = jage::scene::EntityName;
using Mat4 = jage::scene::Mat4;
using LocalToWorld = jage::scene::LocalToWorld;
using SceneOrigin = jage::scene::SceneOrigin;
static const jage::schema::Registration g_world_space_enum{[] {
    jage::schema::register_enum("WorldSpace", jage::schema::EnumTraits<WorldSpace>::entries, JAGE_SCHEMA_MODULE);
}};
JAGE_COMPONENT_IMPL(Transform, 1) {
    b.doc("Local pose in JAGE's right-handed, Y-up frame (+X right, +Y up): an identity Camera looks along -Z, while glTF and voxel models face +Z");
    // a position to the millimetre; four lanes each half a ten-thousandth off turn by 0.0002, a millimetre at five metres
    JAGE_FIELD(position).interpolated().predicted().quantize_step(0.001).doc("local position");
    JAGE_FIELD(rotation).interpolated().predicted().quantize_step(0.0001).doc("local rotation");
    JAGE_FIELD(scale).predicted().quantize_step(0.001).doc("local scale");
}
JAGE_COMPONENT_IMPL(AffineTransform, 1) {
    JAGE_FIELD(matrix).doc("column-major 3x4 affine matrix (X, Y, Z basis axes, then translation)");
}

JAGE_COMPONENT_IMPL(WorldPosition, 1) {
    JAGE_FIELD(ecef).ecef().interpolated().predicted().quantize_step(0.001).doc("world position in double metres (ECEF in Geodetic space, engine axes in Flat space)");
    JAGE_FIELD(rotation).interpolated().predicted().quantize_step(0.0001).doc("orientation in double (level frame in Geodetic space, engine axes in Flat space)");
}
JAGE_COMPONENT_IMPL(WorldSpaceConfig, 1) {
    JAGE_FIELD(space).doc("coordinate space of the world: Local, Flat or Geodetic");
}
JAGE_STRUCT_IMPL(Mat4, 1) { JAGE_FIELD(m).doc("column-major elements: m[col * 4 + row]"); }
JAGE_COMPONENT_IMPL(LocalToWorld, 1) { JAGE_FIELD(value).read_only().doc("world matrix, composed by the transform system from Transform along Parent"); }
static const jage::schema::Registration jage_transform_registration{[] {
    jage::ecs::imply_component(jage::ecs::type_id<Transform>(), jage::ecs::type_id<LocalToWorld>());
    jage::ecs::imply_component(jage::ecs::type_id<AffineTransform>(), jage::ecs::type_id<LocalToWorld>());
    jage::sim::register_world_systems(&jage::scene::attach_transform_system);
    jage::sim::register_frame_composer([](jage::ecs::World& w) { (void)jage::scene::compose_scheduled(w); });
}};
JAGE_COMPONENT_IMPL(SceneOrigin, 2) {
    JAGE_FIELD(ecef).ecef().read_only().doc("the floating origin the root transforms are relative to, metres in double; written with them");
    JAGE_FIELD(frame_ecef).ecef().read_only().doc("the WorldOrigin's authored frame, stamped with the origin");
    JAGE_FIELD(moves).read_only().doc("how often it moved");
    JAGE_FIELD(space).read_only().doc("coordinate space of the floating origin: Flat or Geodetic");
}
JAGE_MIGRATION(SceneOrigin, 1)(jage::core::json::Value& o) {
    using jage::core::json::Value;
    if (o.find("frame_ecef") != nullptr) return;
    const Value* ecef = o.find("ecef");
    o.set("frame_ecef", ecef != nullptr ? Value(*ecef) : Value(jage::core::json::Array{Value(0.0), Value(0.0), Value(0.0)}));
}
JAGE_COMPONENT_IMPL(Enabled, 1) { JAGE_FIELD(value).doc("false disables the subtree at instantiation of a scene or prefab. SetEnabled changes one entity. To hide a group, save its enabled members, disable them and restore only those members."); }
JAGE_COMPONENT_IMPL(SceneOwner, 1) {
    b.engine_owned();
    JAGE_FIELD(scene).read_only().doc("handle of the scene that owns the entity, set by the scene manager");
}
JAGE_COMPONENT_IMPL(PrefabTemplate, 1) { b.engine_owned(); }
static const jage::schema::Registration jage_prefab_template_marker{[] { jage::ecs::mark_prefab_component(jage::ecs::type_id<PrefabTemplate>()); }};
using PrefabTemplateHidden = jage::scene::PrefabTemplateHidden;
JAGE_COMPONENT_IMPL(PrefabTemplateHidden, 1) { b.engine_owned(); }
static const jage::schema::Registration jage_prefab_hidden_marker{[] { jage::ecs::mark_prefab_disabled_component(jage::ecs::type_id<PrefabTemplateHidden>()); }};
JAGE_COMPONENT_IMPL(EntityName, 1) { JAGE_FIELD(name).doc("a name code gave the entity at run time"); }
using SceneToolPoint = jage::scene::SceneToolPoint;
using SceneToolRecipe = jage::scene::SceneToolRecipe;
JAGE_STRUCT_IMPL(SceneToolPoint, 1) {
    JAGE_FIELD(position).doc("in the object's space");
    JAGE_FIELD(normal).doc("the surface's, in the object's space");
    JAGE_FIELD(radius).range(0.01, 64).doc("the brush there, in metres");
    JAGE_FIELD(density).range(0, 4).doc("how much grows there");
    JAGE_FIELD(stroke).doc("which stroke it belongs to");
    JAGE_FIELD(erase).doc("nothing grows here");
}
JAGE_COMPONENT_IMPL(SceneToolRecipe, 1) {
    b.bake_input();
    JAGE_FIELD(tool).read_only().doc("the project's [SceneTool] class that made the object");
    JAGE_FIELD(version).read_only().doc("the tool's version that made it");
    JAGE_FIELD(seed).doc("another number, another result of the same strokes");
    JAGE_FIELD(made).read_only().doc("what the meshes were made from: a hash of the points, the seed and the settings");
    JAGE_FIELD(owner).read_only().doc("the object its mesh file is for");
    JAGE_FIELD(points).doc("the strokes' points");
}
using PaintedStroke = jage::scene::PaintedStroke;
using PaintedSpot = jage::scene::PaintedSpot;
using PaintedObjects = jage::scene::PaintedObjects;
using PaintedBy = jage::scene::PaintedBy;
JAGE_STRUCT_IMPL(PaintedStroke, 2) {
    JAGE_FIELD(mode).range(0, 3).doc("0 paints, 1 erases, 2 thins out, 3 replaces");
    JAGE_FIELD(density).range(0, 100).doc("the share of the places that is taken");
    JAGE_FIELD(soft).range(0, 1).doc("the share of the brush that fades out");
    JAGE_FIELD(only).doc("the one entry of the set it was for; empty: all");
    JAGE_FIELD(terrain).doc("it painted on terrain");
    JAGE_FIELD(objects).doc("it painted on meshes");
    JAGE_FIELD(layers).doc("the render layers of the meshes it painted on, as their mask");
    JAGE_FIELD(points).doc("how many of the object's points are its, after those of the strokes before it");
    JAGE_FIELD(goes_on).doc("the rest of the last stroke of the set's object before this one");
}
// version 2: what it painted on and how many points are its; one of version 1 painted on everything, its count comes with its object
JAGE_MIGRATION(PaintedStroke, 1)(jage::core::json::Value&) {}
JAGE_STRUCT_IMPL(PaintedSpot, 1) {
    JAGE_FIELD(x).doc("metres in the world");
    JAGE_FIELD(z).doc("metres in the world");
    JAGE_FIELD(radius).range(0, 200).doc("nothing of its kind is painted again this near");
    JAGE_FIELD(kind).range(0, 3).doc("0 a tree, 1 a rock, 2 a bush, 3 undergrowth");
}
JAGE_COMPONENT_IMPL(PaintedObjects, 2) {
    b.bake_input();
    JAGE_FIELD(set).read_only().doc("the paint set its objects are of: assets/paint/<set>.paint.json");
    JAGE_FIELD(seed).read_only().doc("another number, another forest from the same strokes (paint.again)");
    JAGE_FIELD(density).read_only().doc("times the strokes' density (paint.again)");
    JAGE_FIELD(origin).read_only().doc("where the object stood when it was made: one that was moved since is not painted again");
    JAGE_FIELD(strokes).read_only().doc("what was painted, in order");
    JAGE_FIELD(points).read_only().hidden().doc("the strokes' points, nine numbers each: x, y and z in the world, the ground's normal, the radius, how far above it the ground is looked for, 1 when the stroke went there from the point before");
    JAGE_FIELD(kept_free).read_only().doc("where painted objects were deleted by hand: painting again leaves these places free");
}
// version 2: a point was a struct that named its stroke; now nine numbers in the order of the strokes, each of which counts its own
JAGE_MIGRATION(PaintedObjects, 1)(jage::core::json::Value& v) {
    using jage::core::json::Array;
    using jage::core::json::Type;
    using jage::core::json::Value;
    Value* const strokes = v.find("strokes");
    const Value* const old = v.find("points");
    // one that is written as numbers already stays as it is
    if (old != nullptr && old->type() == Type::Array && !old->as_array().empty() && old->as_array().front().type() != Type::Object) return;
    const std::size_t count = strokes != nullptr && strokes->type() == Type::Array ? strokes->as_array().size() : 0;
    std::vector<Array> of(count);
    std::vector<std::int64_t> points(count, 0);
    const auto three = [](const Value* at, double x, double y, double z, Array& out) {
        const bool list = at != nullptr && at->type() == Type::Array && at->as_array().size() == 3;
        const double fallback[3] = {x, y, z};
        for (std::size_t i = 0; i < 3; ++i) out.emplace_back(list && at->as_array()[i].is_number() ? at->as_array()[i].as_double() : fallback[i]);
    };
    const auto number = [](const Value* at, double fallback) { return at != nullptr && at->is_number() ? at->as_double() : fallback; };
    if (old != nullptr && old->type() == Type::Array) for (const Value& point : old->as_array()) {
        if (point.type() != Type::Object) continue;
        const double stroke = number(point.find("stroke"), 0);
        if (stroke < 0 || stroke >= static_cast<double>(count)) continue;
        const std::size_t k = static_cast<std::size_t>(stroke);
        const Value* const joined = point.find("joined");
        three(point.find("position"), 0, 0, 0, of[k]);
        three(point.find("normal"), 0, 1, 0, of[k]);
        of[k].emplace_back(number(point.find("radius"), 4));
        of[k].emplace_back(number(point.find("lift"), 60));
        of[k].emplace_back(joined != nullptr && joined->type() == Type::Bool && joined->as_bool() ? 1.0 : 0.0);
        ++points[k];
    }
    Array flat;
    for (std::size_t k = 0; k < count; ++k) {
        for (Value& f : of[k]) flat.push_back(std::move(f));
        if (Value& stroke = strokes->as_array()[k]; stroke.type() == Type::Object) stroke.set("points", Value(points[k]));
    }
    v.set("points", Value(std::move(flat)));
}
// version 2: the spacing of the pattern it was made with; 0 for one of version 1, which is read as the spacing its entry has today
JAGE_MIGRATION(PaintedBy, 1)(jage::core::json::Value&) {}
JAGE_COMPONENT_IMPL(PaintedBy, 2) {
    b.bake_input();
    JAGE_FIELD(entry).read_only().doc("the entry of the paint set");
    JAGE_FIELD(place).read_only().doc("the place of the set's pattern it stands on");
    JAGE_FIELD(seed).read_only().doc("the seed of that pattern");
    JAGE_FIELD(spacing).read_only().doc("the metres between that pattern's places when it was made");
    JAGE_FIELD(made).read_only().doc("what the brush made, as a hash: an object changed since is left alone when it is painted again");
}
JAGE_COMPONENT_IMPL(RngStream, 1) {
    JAGE_FIELD(seed).doc("scenario seed");
    JAGE_FIELD(subsystem).doc("fnv1a64 of the subsystem name");
    JAGE_FIELD(entity).doc("entity or stream key");
    JAGE_FIELD(index).doc("sub-stream index of that entity");
    JAGE_FIELD(block).doc("Philox block holding the next value");
    JAGE_FIELD(position).doc("next 64-bit word in that block, 0 to 3").range(0, 3);
}

namespace jage::scene {
namespace {
struct ActiveScenes {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint32_t> by_world;
};
ActiveScenes& active_scenes() {
    static auto* scenes = new ActiveScenes;
    return *scenes;
}
}  // namespace

void set_active_scene_id(std::uint64_t world_id, std::uint32_t scene_id) noexcept {
    auto& scenes = active_scenes();
    const std::lock_guard<std::mutex> lock(scenes.mutex);
    if (scene_id == 0) scenes.by_world.erase(world_id);
    else scenes.by_world[world_id] = scene_id;
}

std::uint32_t active_scene_id(std::uint64_t world_id) noexcept {
    auto& scenes = active_scenes();
    const std::lock_guard<std::mutex> lock(scenes.mutex);
    const auto it = scenes.by_world.find(world_id);
    return it == scenes.by_world.end() ? 0u : it->second;
}

void link_builtin_components() noexcept {}
}  // namespace jage::scene
