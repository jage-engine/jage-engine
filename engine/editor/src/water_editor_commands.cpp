// Water, weather and sky in the editor (manuals 37 and 38, "Editor"): the ocean, lakes, rivers, buoyancy, dry volumes, the weather, its
// zones and the sky as undoable edits, and the water and the weather at a point; each a `jage edit` and MCP command.
#include <algorithm>
#include <array>
#include <optional>
#include <set>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "held_prefabs.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/spline/mouth.hpp"
#include "jage/streaming/cloud_ground.hpp"
#include "jage/spline/spline.hpp"
#include "jage/terrain/region.hpp"
#include "jage/water/dry.hpp"
#include "spline_tool.hpp"
#include "jage/water/bank_build.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/regions.hpp"
#include "jage/core/detmath.hpp"
#include "jage/water/river_current.hpp"
#include "document_world.hpp"
#include "environment_inspector.hpp"
#include "terrain_edit.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace wa = jage::water;
namespace wt = jage::weather;

enum class Got { Absent, Ok, Bad };
Got vector_arg(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->is_null()) return Got::Absent;
    if (v->type() != Type::Array || v->as_array().size() != n) return Got::Bad;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number() || !std::isfinite(v->as_array()[i].as_double())) return Got::Bad;
        out[i] = v->as_array()[i].as_double();
    }
    return Got::Ok;
}
Value vec(schema::Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
std::string hex16(std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); return buf; }
bool finite_args(const CommandArgs& a, std::initializer_list<const char*> keys, std::string& error) {
    for (const char* k : keys)
        if (a.get(k) != nullptr && !(a.get(k)->is_number() && std::isfinite(a.get(k)->as_double()))) { error = std::string(k) + " is a number"; return false; }
    return true;
}
float fnum(const CommandArgs& a, const char* key, float fallback, float lo, float hi) { return static_cast<float>(std::clamp(a.num(key, static_cast<double>(fallback)), static_cast<double>(lo), static_cast<double>(hi))); }

scene::LocalId id_arg(Session& s, const CommandArgs& a, const char* key = "id") {
    const std::string v = a.str(key);
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}
const Value* component(const scene::Entity& e, std::string_view type) {
    const auto it = e.components.find(std::string(type));
    return it != e.components.end() ? &it->second : nullptr;
}
template <class T> void read_component(const scene::Entity& e, std::string_view type, T& out) {
    const Value* v = component(e, type);
    const schema::Type* st = schema::find_type(type);
    if (v == nullptr || st == nullptr) return;
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*st, *v, &out, issues, scene::scene_ref_codec());
}
template <class T> Value component_value(std::string_view type, const T& c) { return schema::to_json(*schema::find_type(type), &c, scene::scene_ref_codec()); }
// the first entity of the document carrying a component (the world's Ocean, Weather and Sky are singletons)
scene::LocalId first_with(const scene::Document& d, std::string_view type) {
    for (const scene::LocalId id : d.all()) if (const scene::Entity* e = d.find(id); e != nullptr && component(*e, type) != nullptr) return id;
    return {};
}

// an enum by its schema name: the names the inspector shows
template <class E> bool enum_arg(const CommandArgs& a, const char* key, std::span<const std::string_view> names, E& out, std::string& error) {
    if (a.get(key) == nullptr) return true;
    const std::string v = a.str(key);
    std::uint8_t i = 0;
    std::string list;
    for (const std::string_view n : names) {
        if (n == v) { out = static_cast<E>(i); return true; }
        list += (list.empty() ? "" : ", ") + std::string(n);
        ++i;
    }
    error = std::string(key) + ": " + list + ", not '" + v + "'";
    return false;
}
constexpr std::string_view kOceanPresets[] = {"Calm", "Tropical", "Moonlit", "Swell", "Storm", "Hurricane", "Custom"};
constexpr std::string_view kTiers[] = {"Auto", "Low", "Medium", "High"};
constexpr std::string_view kLinks[] = {"Follow", "Manual"};
constexpr std::string_view kKinds[] = {"Lake", "River"};
constexpr std::string_view kWaters[] = {"Sea", "All", "Off"};
constexpr std::string_view kDryShapes[] = {"Box", "Mesh", "Mask"};
constexpr std::string_view kWeathers[] = {"Clear", "Overcast", "Rain", "Storm", "Custom", "Scattered"};
constexpr std::string_view kCloudTiers[] = {"Auto", "Layer", "Volumetric", "Off"};
constexpr std::string_view kSunShadows[] = {"Mean", "Disc"};
constexpr std::string_view kCloudShadings[] = {"Shell", "Volume"};
constexpr std::string_view kCloudForms[] = {"Types", "Field"};
constexpr std::string_view kCloudHeights[] = {"Sea", "Ground"};
constexpr std::string_view kRainSources[] = {"Clouds", "Everywhere"};
constexpr std::string_view kFogSources[] = {"Weather", "Environment"};
constexpr std::string_view kZoneShapes[] = {"Box", "Sphere"};

CommandResult commit(Session& s, scene::LocalId id, std::vector<scene::Command> batch, Object extra) {
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    extra.emplace(extra.begin(), "id", Value(id.str()));
    return CommandResult::success(Value(std::move(extra)));
}

// The entity a singleton command edits: the existing one, or a new one named `name` (its ids recorded so a replay makes the same files).
struct Target { scene::LocalId id; bool created = false; std::uint64_t stable = 0; };
bool new_target(const scene::Document& d, const CommandArgs& a, std::string_view name, Target& t, std::vector<scene::Command>& batch, std::string& error) {
    t.id = a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"));
    if (!t.id.valid() || d.find(t.id) != nullptr) { error = "entity: " + a.str("entity") + " is not a free local id"; return false; }
    t.stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
    scene::Command create = scene::cmd_create(a.str("name", std::string(name)), scene::LocalId{}, 0xFFFFFFFFu, t.id);
    create.stable = t.stable;
    batch.push_back(create);
    t.created = true;
    return true;
}
bool target_of(Session& s, const CommandArgs& a, std::string_view type, std::string_view name, Target& t, std::vector<scene::Command>& batch, std::string& error) {
    const scene::Document& d = *s.active()->doc;
    t.id = first_with(d, type);
    return t.id.valid() || new_target(d, a, name, t, batch, error);
}
// the log records the ids a new entity got
void record_ids(CommandResult& r, const CommandArgs& a, const Target& t) {
    if (!r.ok || !t.created) return;
    Object o = a.params.type() == Type::Object ? a.params.as_object() : Object{};
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "entity" || kv.first == "stable"; }), o.end());
    o.emplace_back("entity", Value(t.id.str()));
    o.emplace_back("stable", Value(hex16(t.stable)));
    r.value.as_object().emplace_back("created", Value(t.id.str()));
    r.resolved = Value(std::move(o));
}

// the new entity is selected, in the chunk that a streamed world put it in
void select_made(Session& s, CommandResult& r, scene::LocalId id) {
    const Value at(s.select_created(id).str());
    r.value.set("id", at);
    r.value.set("created", at);
}

// ---- shore surf (manual 37, "Shore surf"): the ten values on an Ocean or a lake --------------------------------------------------

constexpr const char* kSurfArgs[10] = {"surf_height", "surf_wavelength", "surf_speed", "surf_band", "surf_reach", "surf_foam", "surf_variation", "surf_breakup", "surf_channels", "surf_drying"};
template <class T> void surf_args(const CommandArgs& a, T& body) {
    constexpr float lo[10] = {0, 2, 0.5f, 0.5f, 0, 0, 0, 0, 0, 0}, hi[10] = {10, 500, 40, 500, 200, 4, 1, 1, 1, 15};
    float* field[10] = {&body.surf_height, &body.surf_wavelength, &body.surf_speed, &body.surf_band, &body.surf_reach, &body.surf_foam, &body.surf_variation, &body.surf_breakup, &body.surf_channels, &body.surf_drying};
    for (std::size_t k = 0; k < 10; ++k) if (a.get(kSurfArgs[k]) != nullptr) *field[k] = fnum(a, kSurfArgs[k], *field[k], lo[k], hi[k]);
}
template <class T> Value surf_value(const T& body) {
    return Value(Object{{"height", Value(static_cast<double>(body.surf_height))}, {"wavelength", Value(static_cast<double>(body.surf_wavelength))}, {"speed", Value(static_cast<double>(body.surf_speed))},
                        {"band", Value(static_cast<double>(body.surf_band))}, {"reach", Value(static_cast<double>(body.surf_reach))}, {"foam", Value(static_cast<double>(body.surf_foam))},
                        {"variation", Value(static_cast<double>(body.surf_variation))}, {"breakup", Value(static_cast<double>(body.surf_breakup))}, {"channels", Value(static_cast<double>(body.surf_channels))}, {"drying", Value(static_cast<double>(body.surf_drying))}});
}

// the underwater view's values (manual 37, "Under water") on an Ocean, a lake or a river
template <class T> void underwater_args(const CommandArgs& a, T& body) {
    for (const auto& [name, field] : {std::pair<const char*, float*>{"caustics", &body.caustics}, {"shafts", &body.shafts}, {"underwater_distortion", &body.underwater_distortion}})
        if (a.get(name) != nullptr) *field = fnum(a, name, *field, 0, 1);
}
template <class T> Value underwater_value(const T& body) {
    return Value(Object{{"caustics", Value(static_cast<double>(body.caustics))}, {"shafts", Value(static_cast<double>(body.shafts))}, {"distortion", Value(static_cast<double>(body.underwater_distortion))}});
}

// ---- ocean.add ---------------------------------------------------------------------------------------------------------------

CommandResult ocean_add(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"level", "seed", "wind_speed", "wind_direction", "render_distance", "surf_height", "surf_wavelength", "surf_speed", "surf_band", "surf_reach", "surf_foam", "surf_variation", "surf_breakup", "surf_channels", "surf_drying", "caustics", "shafts", "underwater_distortion"}, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Target t;
    if (!target_of(s, a, "Ocean", "Ocean", t, batch, error)) return CommandResult::fail(error);
    wa::Ocean o;
    scene::Transform tr;
    if (!t.created) {
        const scene::Entity& e = *s.active()->doc->find(t.id);
        read_component(e, "Ocean", o);
        read_component(e, "Transform", tr);
    }
    if (!enum_arg(a, "preset", kOceanPresets, o.preset, error) || !enum_arg(a, "tier", kTiers, o.tier, error) || !enum_arg(a, "weather", kLinks, o.weather, error)) return CommandResult::fail(error);
    if (a.get("seed") != nullptr) o.seed = static_cast<std::uint32_t>(std::clamp(a.num("seed"), 0.0, 4294967295.0));
    if (a.get("wind_speed") != nullptr) o.wind_speed = fnum(a, "wind_speed", o.wind_speed, 0, 60);
    if (a.get("wind_direction") != nullptr) o.wind_direction = fnum(a, "wind_direction", o.wind_direction, -360, 360);
    if (a.get("render_distance") != nullptr) o.render_distance = fnum(a, "render_distance", o.render_distance, 100, 100000);
    if (a.get("level") != nullptr) tr.position.y = static_cast<float>(a.num("level"));
    surf_args(a, o);
    underwater_args(a, o);
    batch.push_back(scene::cmd_set_component(t.id, "Transform", component_value("Transform", tr)));
    batch.push_back(scene::cmd_set_component(t.id, "Ocean", component_value("Ocean", o)));
    const wa::Sampler sampler(wa::sea_state(o));
    CommandResult r = commit(s, t.id, std::move(batch), Object{{"level", Value(static_cast<double>(tr.position.y))}, {"significant_wave_height", Value(static_cast<double>(sampler.significant_wave_height()))}, {"surf", surf_value(o)}, {"underwater", underwater_value(o)}});
    record_ids(r, a, t);
    if (r.ok && t.created) for (const char* key : {"id", "created"}) r.value.set(key, Value(s.landed(t.id).id.str()));
    return r;
}

// ---- water.add ---------------------------------------------------------------------------------------------------------------

// a lake's box fitted to what the entity draws: a CSG brush's or body's size
bool fitted_size(const scene::Entity& e, double* size) {
    if (const Value* b = component(e, "CsgBrush")) return vector_arg(b->find("size"), size, 3) == Got::Ok;
    if (const Value* c = component(e, "CsgBody"); c != nullptr && c->find("source") != nullptr) return vector_arg(c->find("source")->find("size"), size, 3) == Got::Ok;
    return false;
}

CommandResult water_add(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"flow_speed", "depth", "clarity", "roughness", "foam", "surf_height", "surf_wavelength", "surf_speed", "surf_band", "surf_reach", "surf_foam", "surf_variation", "surf_breakup", "surf_channels", "surf_drying", "caustics", "shafts", "underwater_distortion"}, error)) return CommandResult::fail(error);
    wa::Water w;
    if (!enum_arg(a, "kind", kKinds, w.kind, error)) return CommandResult::fail(error);
    scene::Document& d = *s.active()->doc;
    double size[3] = {10, 2, 10}, flow[2] = {0, 0}, pos[3] = {0, 0, 0};
    const Got got_size = vector_arg(a.get("size"), size, 3), got_flow = vector_arg(a.get("flow"), flow, 2), got_pos = vector_arg(a.get("position"), pos, 3);
    if (got_size == Got::Bad || got_pos == Got::Bad) return CommandResult::fail("size and position: [x, y, z]");
    if (got_flow == Got::Bad) return CommandResult::fail("flow: [x, z] in m/s");
    std::vector<scene::Command> batch;
    scene::LocalId id;
    Target t;
    bool have_size = got_size == Got::Ok;
    if (a.str("id").empty() && got_pos == Got::Ok) {
        // a new lake where the position says
        if (w.kind == wa::WaterKind::River) return CommandResult::fail("a river is the water of a spline: pass the id of an entity with a Spline");
        t.id = a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"));
        if (!t.id.valid() || d.find(t.id) != nullptr) return CommandResult::fail("entity: " + a.str("entity") + " is not a free local id");
        t.stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
        scene::Command create = scene::cmd_create(a.str("name", "Lake"), scene::LocalId{}, 0xFFFFFFFFu, t.id);
        create.stable = t.stable;
        batch.push_back(create);
        scene::Transform tr;
        tr.position = {static_cast<float>(pos[0]), static_cast<float>(pos[1]), static_cast<float>(pos[2])};
        batch.push_back(scene::cmd_set_component(t.id, "Transform", component_value("Transform", tr)));
        t.created = true;
        id = t.id;
    } else {
        id = id_arg(s, a);
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no entity " + id.str());
        const bool had_water = component(*e, "Water") != nullptr;
        if (had_water) read_component(*e, "Water", w);
        if (!enum_arg(a, "kind", kKinds, w.kind, error)) return CommandResult::fail(error);
        if (!entity_has(s, *e, "Transform")) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
        // a new lake on an entity takes the box it draws
        if (!have_size && !had_water && w.kind == wa::WaterKind::Lake) have_size = fitted_size(*e, size);
        if (w.kind == wa::WaterKind::River) {
            if (component(*e, "Spline") == nullptr) return CommandResult::fail("entity " + id.str() + " has no Spline: a river is the water of a spline (spline.add first)");
            // the river's surface is its sweep's ribbon: a flat river profile without colliders unless the entity has a sweep
            if (component(*e, "SplineSweep") == nullptr) {
                spline::SplineSweep sweep;
                std::vector<schema::Vec2> profile;
                bool closed = false;
                (void)spline::profile_preset("river", profile, closed);
                const double width = std::clamp(a.num("width", 4), 0.5, 1000.0);
                sweep.profile.clear();
                for (const schema::Vec2& p : profile) sweep.profile.push_back(schema::Vec2{static_cast<float>(static_cast<double>(p.x) * width / 4.0), p.y});
                sweep.colliders = spline::SweepColliders::None;
                sweep.cast_shadows = false;
                batch.push_back(scene::cmd_set_component(id, "SplineSweep", component_value("SplineSweep", sweep)));
            }
        }
    }
    if (have_size) w.size = {static_cast<float>(size[0]), static_cast<float>(size[1]), static_cast<float>(size[2])};
    if (got_flow == Got::Ok) w.flow = {static_cast<float>(flow[0]), static_cast<float>(flow[1])};
    if (a.get("flow_speed") != nullptr) w.flow_speed = fnum(a, "flow_speed", w.flow_speed, -50, 50);
    if (a.get("depth") != nullptr) w.depth = fnum(a, "depth", w.depth, 0, 100);
    if (a.get("clarity") != nullptr) w.clarity = fnum(a, "clarity", w.clarity, 0.1f, 100);
    if (a.get("roughness") != nullptr) w.roughness = fnum(a, "roughness", w.roughness, 0.02f, 0.5f);
    if (a.get("foam") != nullptr) w.foam = fnum(a, "foam", w.foam, 0, 4);
    surf_args(a, w);
    underwater_args(a, w);
    batch.push_back(scene::cmd_set_component(id, "Water", component_value("Water", w)));
    CommandResult r = commit(s, id, std::move(batch), Object{{"kind", Value(std::string(w.kind == wa::WaterKind::River ? "River" : "Lake"))}, {"size", vec(w.size)}, {"surf", surf_value(w)}, {"underwater", underwater_value(w)}});
    record_ids(r, a, t);
    if (r.ok && t.created) select_made(s, r, id);
    return r;
}

CommandResult water_outline(Session& s, const CommandArgs& a) {
    const auto id = id_arg(s, a);
    const auto* entity = s.active()->doc->find(id);
    wa::Water body;
    if (!entity || !component(*entity, "Water")) return CommandResult::fail("select a lake first");
    read_component(*entity, "Water", body);
    if (body.kind != wa::WaterKind::Lake) return CommandResult::fail("only a lake takes an outline");
    const bool present = component(*entity, "LakeOutline") != nullptr;
    if (a.flag("box")) {
        if (!present) return CommandResult::fail("this lake is already a box");
        return commit(s, id, {scene::cmd_remove_component(id, "LakeOutline")}, Object{{"box", Value(true)}});
    }
    wa::LakeOutline outline;
    const auto* rings = a.get("rings");
    if (rings) {
        if (rings->type() != Type::Array || rings->as_array().empty()) return CommandResult::fail("rings needs a shore and optional islands");
        for (const auto& row : rings->as_array()) {
            if (row.type() != Type::Array || row.as_array().size() < 3) return CommandResult::fail("each ring needs at least three [x,z] points");
            if (!outline.points.empty()) outline.islands.push_back(static_cast<std::uint32_t>(outline.points.size()));
            for (const auto& pair : row.as_array()) {
                double xz[2];
                if (vector_arg(&pair, xz, 2) != Got::Ok || std::abs(xz[0]) > 1e7 || std::abs(xz[1]) > 1e7)
                    return CommandResult::fail("a ring point must be [x,z] in the lake's space");
                outline.points.push_back({float(xz[0]), float(xz[1])});
            }
        }
    } else if (present) read_component(*entity, "LakeOutline", outline);
    else {
        const float x = body.size.x / 2, z = body.size.z / 2;
        outline.points = {{-x,-z}, {x,-z}, {x,z}, {-x,z}};
    }
    std::string error;
    std::uint64_t ring = 0;
    if (!a.whole("ring", 0, 0, outline.islands.size(), ring, error)) return CommandResult::fail(error);
    if (const auto* flags = a.get("smooth")) {
        if (flags->type() != Type::Array || flags->as_array().size() != outline.islands.size() + 1)
            return CommandResult::fail("smooth needs one boolean for each ring");
        outline.smooth.clear();
        for (const auto& flag : flags->as_array()) {
            if (flag.type() != Type::Bool) return CommandResult::fail("smooth flags must be true or false");
            outline.smooth.push_back(flag.as_bool() ? 1 : 0);
        }
    }
    if (!finite_args(a, {"chord_error"}, error)) return CommandResult::fail(error);
    if (a.get("chord_error")) outline.chord_error = float(a.num("chord_error"));
    const auto m = scene::document_world_matrix(*s.active()->doc, id);
    const auto shape = wa::lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])});
    if (!shape.error.empty()) return CommandResult::fail(shape.error);
    Object out{{"ring", whole(ring)}, {"segments", whole(shape.edges.size())}, {"rings", whole(outline.islands.size() + 1)}};
    auto result = commit(s, id, {scene::cmd_set_component(id, "LakeOutline", component_value("LakeOutline", outline))}, std::move(out));
    if (result.ok) edit_lake_ring(s, id, static_cast<std::size_t>(ring));
    return result;
}

bool outline_action(Session& s, std::string_view entity, const Value&, Value& out) {
    const auto id = scene::LocalId::parse(entity);
    const auto* row = s.active() ? s.active()->doc->find(id) : nullptr;
    wa::Water body;
    if (!row) return false;
    read_component(*row, "Water", body);
    out = Value(Object{{"id", Value(entity)}});
    return body.kind == wa::WaterKind::Lake;
}

constexpr CommandParam kOutline[] = {
    {"id", "string", "lake entity (default the primary)", false},
    {"rings", "array", "local [x,z] point arrays, shore first, then islands (default edit the outline or start at the box)", false},
    {"ring", "number", "ring to edit with the spline tool, 0 for the shore", false},
    {"smooth", "array", "one boolean per ring, false for straight edges", false},
    {"chord_error", "number", "maximum deviation in metres for smooth rings (default 0.05)", false},
    {"box", "bool", "remove the outline and use the original box", false}};

// ---- water.excluder.add and water.excluder.mask (manual 37, "Dry volumes") -------------------------------------------------------

// A 16-digit hex id, or a path relative to assets/; a model's is its first mesh.
bool dry_asset_arg(Session& s, const std::string& text, bool mesh, std::uint64_t& id, std::string& error) {
    if (text.size() == 16 && text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) { id = assets::AssetId::parse(text).value; return true; }
    const auto record = s.assets() != nullptr ? s.assets()->find_path(text) : nullptr;
    if (record == nullptr) { error = "no asset at " + text + " (a path relative to assets/, or its id)"; return false; }
    id = record->id.value;
    if (!mesh) return true;
    for (const assets::SubAsset& sub : record->subassets) if (sub.name.starts_with("mesh:")) { id = sub.id.value; return true; }
    error = text + " has no mesh";
    return false;
}

struct HullWork {
    wa::HullMesh mesh;
    wa::DryField field;
    std::string reason, error, token;
    bool preview = false;
};

void prepare_hull(assets::Database& db, const wa::WaterExcluder& x, const std::string& request, HullWork& work) {
    wa::HullMesh source;
    db.ensure_indexed();
    if (!wa::read_hull(db, x.mesh.id, source, work.error)) return;
    if (!x.outline && request.empty() && wa::close_hull(source, work.mesh, work.reason)) {
        (void)wa::make_mesh_field(work.mesh.positions, work.mesh.indices, work.field, work.error);
        return;
    }
    work.preview = request == "Preview" || !work.reason.empty();
    if (!wa::hull_outline(source, work.mesh, work.error)) {
        if (!work.reason.empty()) work.error = work.reason + ". Cannot make an outline: " + work.error + ". Supply a closed hull mesh.";
        return;
    }
    std::uint64_t key = core::xxh64(source.indices.data(), source.indices.size() * sizeof(std::uint32_t), x.mesh.id);
    for (const auto& p : source.positions) {
        const float xyz[] = {p.x, p.y, p.z};
        key = core::xxh64(xyz, sizeof xyz, key);
    }
    work.token = hex16(core::xxh64(&x.center, sizeof x.center, key));
    if (!work.preview && !request.empty() && request != work.token) { work.error = "hull preview does not match the model and centre. Run hull=Preview again."; return; }
    (void)wa::make_mesh_field(work.mesh.positions, work.mesh.indices, work.field, work.error);
}

std::string hull_svg(const std::vector<schema::Vec3>& lines, int view) {
    const auto xy = [view](schema::Vec3 p) { return std::array<double, 2>{static_cast<double>(view == 2 ? p.z : p.x), static_cast<double>(view == 0 ? p.z : -p.y)}; };
    auto lo = xy(lines.front()), hi = lo;
    for (const auto& p : lines) for (std::size_t k = 0; k < 2; ++k) {
        lo[k] = std::min(lo[k], xy(p)[k]);
        hi[k] = std::max(hi[k], xy(p)[k]);
    }
    const double scale = 300 / std::max({hi[0] - lo[0], hi[1] - lo[1], 0.0001});
    std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 320"><path fill="none" stroke="#1489ac" d=")";
    bool first = true;
    for (const auto& p : lines) {
        const auto v = xy(p);
        svg += (first ? "M" : "L") + std::to_string(160 + (v[0] - (lo[0] + hi[0]) / 2) * scale) + " " + std::to_string(160 + (v[1] - (lo[1] + hi[1]) / 2) * scale);
        first = !first;
    }
    return svg + R"("/></svg>)";
}

CommandResult show_hull(Session& s, scene::LocalId id, const CommandArgs& a, const wa::WaterExcluder& x, const HullWork& work) {
    OpenDocument::HullPreview preview;
    preview.entity = id;
    preview.apply = a.params;
    if (const auto* entity = s.active()->doc->find(id)) {
        preview.stable = entity->stable;
        preview.apply.set("id", Value(id.str()));
    }
    preview.apply.set("hull", Value(work.token));
    Array vertices, indices;
    for (auto v : work.mesh.positions) {
        v.x += x.center.x; v.y += x.center.y; v.z += x.center.z;
        vertices.push_back(vec(v));
    }
    for (std::size_t k = 0; k < work.mesh.indices.size(); ++k) {
        indices.push_back(whole(work.mesh.indices[k]));
        for (const auto i : {k, k - k % 3 + (k + 1) % 3}) {
            const auto v = work.mesh.positions[work.mesh.indices[i]];
            preview.lines.push_back({v.x + x.center.x, v.y + x.center.y, v.z + x.center.z});
        }
    }
    Object reply{{"preview", Value(work.token)}, {"positions", Value(std::move(vertices))}, {"indices", Value(std::move(indices))},
                 {"top", Value(hull_svg(preview.lines, 0))}, {"front", Value(hull_svg(preview.lines, 1))}, {"side", Value(hull_svg(preview.lines, 2))}};
    if (s.active()->doc->find(id)) { s.active()->hull_preview = std::move(preview); s.touch(); }
    if (!work.reason.empty()) return CommandResult::fail(work.reason + ". Inspect the convex sections with hull=Preview and pass hull=<preview id> to use them, or supply a closed mesh.");
    auto result = CommandResult::success(Value(std::move(reply)));
    result.no_step = true;
    return result;
}

CommandResult excluder_add(Session& s, const CommandArgs& a) {
    const std::string request = a.str("hull");
    if (request == "Cancel") {
        s.active()->hull_preview.reset();
        s.touch();
        auto result = CommandResult::success();
        result.no_step = true;
        return result;
    }
    std::string error;
    double size[3] = {10, 10, 10}, center[3] = {0, 0, 0}, pos[3] = {0, 0, 0};
    const Got got_size = vector_arg(a.get("size"), size, 3), got_center = vector_arg(a.get("center"), center, 3), got_pos = vector_arg(a.get("position"), pos, 3);
    if (got_size == Got::Bad || got_center == Got::Bad || got_pos == Got::Bad) return CommandResult::fail("size, center and position: [x, y, z]");
    if (got_size == Got::Ok && !(size[0] > 0 && size[1] > 0 && size[2] > 0)) return CommandResult::fail("size: metres above 0");
    const scene::Document& d = *s.active()->doc;
    wa::WaterExcluder x;
    std::vector<scene::Command> batch;
    scene::LocalId id;
    Target t;
    if (a.str("id").empty() && got_pos == Got::Ok) {
        t.id = a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"));
        if (!t.id.valid() || d.find(t.id) != nullptr) return CommandResult::fail("entity: " + a.str("entity") + " is not a free local id");
        t.stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
        scene::Command create = scene::cmd_create(a.str("name", "Dry Volume"), scene::LocalId{}, 0xFFFFFFFFu, t.id);
        create.stable = t.stable;
        batch.push_back(create);
        scene::Transform tr;
        tr.position = {static_cast<float>(pos[0]), static_cast<float>(pos[1]), static_cast<float>(pos[2])};
        batch.push_back(scene::cmd_set_component(t.id, "Transform", component_value("Transform", tr)));
        t.created = true;
        id = t.id;
    } else {
        id = id_arg(s, a);
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no entity " + id.str());
        if (!entity_has(s, *e, "Transform")) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
        if (component(*e, "WaterExcluder") != nullptr) read_component(*e, "WaterExcluder", x);
        else if (double fitted[3]; got_size == Got::Absent && fitted_size(*e, fitted)) x.size = {static_cast<float>(fitted[0]), static_cast<float>(fitted[1]), static_cast<float>(fitted[2])};
        // a new volume of the shape Mesh takes the mesh the entity draws
        if (const Value* drawn = component(*e, "MeshRenderer"); x.mesh.id == 0 && drawn != nullptr)
            if (const Value* mesh = drawn->find("mesh"); mesh != nullptr && mesh->type() == Type::String) x.mesh.id = assets::AssetId::parse(mesh->as_string()).value;
    }
    if (core::on_frame_thread() && s.assets()) {
        for (const auto key : {"mesh", "mask"}) {
            if (!a.get(key)) continue;
            const auto arg = a.str(key);
            const auto record = s.assets()->find_path(arg);
            assets::detail::ImportWait imports;
            const assets::detail::ImportWait::Watch watch(imports);
            assets::AssetRecord ready;
            std::string part;
            if (!s.assets()->ensure_imported(record ? record->id : assets::AssetId::parse(arg), ready, &part) && imports.requested())
                return after_import(s, a, imports);
        }
    }
    const auto old_shape = x.shape;
    const auto old_mesh = x.mesh.id;
    if (!request.empty()) x.shape = wa::ExcluderShape::Mesh;
    if (a.get("mesh") != nullptr) { if (!dry_asset_arg(s, a.str("mesh"), true, x.mesh.id, error)) return CommandResult::fail(error); x.shape = wa::ExcluderShape::Mesh; }
    if (a.get("mask") != nullptr) { if (!dry_asset_arg(s, a.str("mask"), false, x.mask.id, error)) return CommandResult::fail(error); x.shape = wa::ExcluderShape::Mask; }
    if (!enum_arg(a, "shape", kDryShapes, x.shape, error)) return CommandResult::fail(error);
    if (!request.empty() && x.shape != wa::ExcluderShape::Mesh) return CommandResult::fail("hull needs shape=Mesh");
    if (old_shape != x.shape) x.waters = x.shape == wa::ExcluderShape::Mesh ? wa::ExcluderWaters::All : wa::ExcluderWaters::Sea;
    if (!enum_arg(a, "waters", kWaters, x.waters, error)) return CommandResult::fail(error);
    if (old_mesh != x.mesh.id || x.shape != wa::ExcluderShape::Mesh) x.outline = false;
    if (got_size == Got::Ok) x.size = {static_cast<float>(size[0]), static_cast<float>(size[1]), static_cast<float>(size[2])};
    if (got_center == Got::Ok) x.center = {static_cast<float>(center[0]), static_cast<float>(center[1]), static_cast<float>(center[2])};
    if (x.shape != wa::ExcluderShape::Mesh) x.mesh.id = 0;
    if (x.shape != wa::ExcluderShape::Mask) x.mask.id = 0;
    const std::uint64_t asset = x.shape == wa::ExcluderShape::Mesh ? x.mesh.id : x.mask.id;
    if (x.shape != wa::ExcluderShape::Box && asset == 0) return CommandResult::fail(x.shape == wa::ExcluderShape::Mesh ? "mesh: a closed mesh or an open hull, by path relative to assets/ or id" : "mask: a texture's path relative to assets/, or its id (water.excluder.mask makes one from the ground)");
    const auto apply = [a, id, t, batch](Session& editor, const wa::WaterExcluder& volume) {
        auto edits = batch;
        edits.push_back(scene::cmd_set_component(id, "WaterExcluder", component_value("WaterExcluder", volume)));
        Object extra{{"shape", Value(std::string(kDryShapes[static_cast<std::size_t>(volume.shape)]))}, {"waters", Value(std::string(kWaters[static_cast<std::size_t>(volume.waters)]))},
                     {"outline", Value(volume.outline)}, {"center", vec(volume.center)}, {"size", vec(volume.size)}};
        auto result = commit(editor, id, std::move(edits), std::move(extra));
        record_ids(result, a, t);
        if (result.ok && t.created) select_made(editor, result, id);
        return result;
    };
    if (x.shape == wa::ExcluderShape::Mesh) {
        if (!s.assets() || !s.project()) return CommandResult::fail("open the project to read the hull mesh");
        auto work = std::make_shared<HullWork>();
        auto answer = std::make_shared<std::optional<CommandResult>>();
        const auto read = [work, root = s.project()->resolved_root(), x, request](core::Work&) {
            assets::Database db(root);
            if (!db.open()) { work->error = "cannot read the hull asset database"; return; }
            prepare_hull(db, x, request, *work);
        };
        const auto finish = [work, answer, apply, a, x, id, request, doc = &d, rev = s.active()->revision](Session& editor, bool cancelled) {
            if (cancelled || !editor.active() || editor.active()->doc.get() != doc || editor.active()->revision != rev) {
                *answer = CommandResult::fail("cancelled or the scene changed while reading the hull");
            } else if (!work->error.empty()) {
                *answer = CommandResult::fail(work->error);
            } else if (work->preview) {
                *answer = show_hull(editor, id, a, x, *work);
            } else {
                auto volume = x;
                volume.outline = x.outline || !request.empty();
                wa::bind_dry_field(volume.mesh.id, std::move(work->field), volume.outline);
                editor.active()->hull_preview.reset();
                *answer = apply(editor, volume);
            }
            if (!(**answer).ok && editor.beside_frame()) editor.log(core::Severity::Error, "water", (**answer).error);
        };
        if (!s.look_beside_frame("Read water hull", read, finish, error)) return CommandResult::fail(error);
        if (*answer) return std::move(**answer);
        auto pending = CommandResult::success();
        pending.later = [answer](Session&, CommandResult& result) {
            if (!*answer) return false;
            result = **answer;
            return true;
        };
        return pending;
    }
    if (asset != 0 && s.assets() != nullptr) {
        const auto hold = s.asset_lock();
        if (core::on_frame_thread()) {
            assets::detail::ImportWait imports;
            const assets::detail::ImportWait::Watch watch(imports);
            assets::AssetRecord ready;
            std::string part;
            if (!s.assets()->ensure_imported(assets::AssetId{asset}, ready, &part) && imports.requested())
                return after_import(s, a, imports);
        }
        const wa::DryAsset wanted{asset, x.shape};
        wa::forget_dry_asset(asset);
        if (wa::bind_dry_assets(*s.assets(), {&wanted, 1}) == 0) return CommandResult::fail("the " + std::string(x.shape == wa::ExcluderShape::Mesh ? "mesh" : "mask") + " keeps no water out: the console names the reason");
        wa::forget_dry_asset(asset);
    }
    return apply(s, x);
}

// The sea's level: the first Ocean of the active document, the world's, then any open one.
bool sea_level(Session& s, const scene::Document* world, float& level) {
    std::vector<const scene::Document*> docs{s.active()->doc.get(), world};
    for (const auto& d : s.documents()) docs.push_back(d->doc.get());
    for (const scene::Document* d : docs)
        if (const scene::LocalId id = d != nullptr ? first_with(*d, "Ocean") : scene::LocalId{}; id.valid()) {
            level = prefab_world_matrix(s, *d, id).at(1, 3);
            return true;
        }
    return false;
}

// The world's terrain over [x0, z0, x1, z1] in metres, whole samples inside it.
bool ground_region(std::string_view directory, const scene::WorldGrid& g, const scene::WorldTerrain& surface, const platform::ResolvedRoot* root,
                    const double (&area)[4], wa::GroundGrid& out, std::string& error) {
    const std::uint32_t samples = surface.samples;
    const double spacing = static_cast<double>(static_cast<float>(g.cell) / static_cast<float>(samples - 1));
    std::uint32_t lo[2] = {0, 0}, n[2] = {0, 0};
    const double origin[2] = {static_cast<double>(g.origin_x), static_cast<double>(g.origin_z)};
    const std::uint32_t last[2] = {g.count_x * (samples - 1), g.count_z * (samples - 1)};
    for (int k = 0; k < 2; ++k) {
        const double from = std::clamp(std::ceil((area[k] - origin[k]) / spacing - 1e-6), 0.0, static_cast<double>(last[k])), to = std::clamp(std::floor((area[k + 2] - origin[k]) / spacing + 1e-6), 0.0, static_cast<double>(last[k]));
        if (to - from < 2) { error = "the area holds no ground of the terrain"; return false; }
        lo[k] = static_cast<std::uint32_t>(from);
        n[k] = static_cast<std::uint32_t>(to - from) + 1;
    }
    constexpr std::uint64_t kMostSamples = std::uint64_t{1} << 27u;
    if (std::uint64_t{n[0]} * n[1] > kMostSamples) { error = "the area holds " + std::to_string(std::uint64_t{n[0]} * n[1]) + " samples, at most " + std::to_string(kMostSamples) + ": pass a smaller area"; return false; }
    terrain::Stamp stamp;
    if (!terrain::read_region(directory, surface, g, {lo[0], lo[1], n[0], n[1]}, stamp, error, root)) return false;
    out.width = n[0];
    out.depth = n[1];
    out.x = origin[0] + lo[0] * spacing;
    out.z = origin[1] + lo[1] * spacing;
    out.spacing = spacing;
    out.heights = std::move(stamp.heights);
    return true;
}

bool ground_over(const TerrainSubject& at, const double (&area)[4], wa::GroundGrid& out, std::string& error) {
    return ground_region(at.directory, at.doc().grid(), at.doc().terrain(), at.root.get(), area, out, error);
}

// the masks' files by where their middles lie, so the same ground gives the same files; hollows with one middle add their extent, a
// ring around a pond, and those with one rectangle a number in the basins' order; `own`: the volume the one mask is for
std::vector<std::string> mask_files(const std::string& folder, std::span<const wa::Basin> basins, const std::string& own) {
    const auto whole = [](double v) { return std::to_string(core::saturate_cast<long long>(std::round(v))); };
    std::vector<std::string> names;
    const auto add_where_shared = [&](const auto& more) {
        std::map<std::string, std::uint32_t> count, seen;
        for (const std::string& n : names) ++count[n];
        for (std::size_t i = 0; i < names.size(); ++i)
            if (const std::string n = names[i]; count[n] > 1) names[i] += more(basins[i], seen[n]++);
    };
    for (const wa::Basin& b : basins) names.push_back(whole((b.min_x + b.max_x) / 2) + "_" + whole((b.min_z + b.max_z) / 2) + (own.empty() ? "" : "_" + own));
    add_where_shared([&](const wa::Basin& b, std::uint32_t) { return "_" + whole(b.max_x - b.min_x) + "x" + whole(b.max_z - b.min_z); });
    add_where_shared([](const wa::Basin&, std::uint32_t nth) { return "_" + std::to_string(nth + 1); });
    for (std::string& n : names) n = folder + "/dry_" + n + "_mask.png";
    return names;
}
std::string mask_png(const wa::Basin& b) {
    assets::Image image;
    image.width = b.width;
    image.height = b.height;
    image.pixels.resize(b.mask.size() * 4);
    for (std::size_t i = 0; i < b.mask.size(); ++i) {
        for (std::size_t c = 0; c < 3; ++c) image.pixels[i * 4 + c] = b.mask[i];
        image.pixels[i * 4 + 3] = 255;
    }
    const std::vector<std::uint8_t> png = assets::encode_png(image);
    return std::string(png.begin(), png.end());
}

// The volumes that name the masks of `basins`, one step with the files from `mark` on.
CommandResult land_masks(Session& s, const std::array<double, 4>& area, const std::vector<wa::Basin>& basins, const std::vector<std::string>& files, const std::string& folder, bool all,
                         scene::LocalId id, wa::WaterExcluder x, const scene::Mat4& pose, float level, std::size_t mark) {
    const scene::Document& d = *s.active()->doc;
    std::vector<scene::Command> batch;
    std::vector<scene::LocalId> made;
    double dry_area = 0, deepest = 0;
    if (all) {
        // the volumes an earlier run made here go: their masks lie in the same folder
        for (const scene::LocalId old : d.all()) {
            const scene::Entity& e = *d.find(old);
            if (component(e, "WaterExcluder") == nullptr) continue;
            wa::WaterExcluder v;
            read_component(e, "WaterExcluder", v);
            const auto record = v.shape == wa::ExcluderShape::Mask && v.mask.id != 0 ? s.assets()->find(assets::AssetId{v.mask.id}) : nullptr;
            const scene::Mat4 m = prefab_world_matrix(s, d, old);
            const double mx = static_cast<double>(m.at(0, 3)), mz = static_cast<double>(m.at(2, 3));
            if (record != nullptr && record->path.starts_with(folder + "/dry_") && mx >= area[0] && mx <= area[2] && mz >= area[1] && mz <= area[3]) batch.push_back(scene::cmd_destroy(old));
        }
    }
    scene::LocalId last;
    for (std::size_t i = 0; i < basins.size(); ++i) {
        const wa::Basin& b = basins[i];
        const auto record = s.assets()->find_path(files[i]);
        if (record == nullptr) return CommandResult::fail("assets/" + files[i] + " has no asset id after the scan");
        const schema::Vec3 middle{static_cast<float>((b.min_x + b.max_x) / 2), (b.bottom + b.top) / 2, static_cast<float>((b.min_z + b.max_z) / 2)};
        x.shape = wa::ExcluderShape::Mask;
        x.outline = false;
        x.mask.id = record->id.value;
        wa::forget_dry_asset(record->id.value);
        x.mesh.id = 0;
        x.size = {static_cast<float>(b.max_x - b.min_x), b.top - b.bottom, static_cast<float>(b.max_z - b.min_z)};
        x.center = {};
        if (!all) x.center = {middle.x - pose.at(0, 3), middle.y - pose.at(1, 3), middle.z - pose.at(2, 3)};
        else {
            id = last = last.valid() ? d.free_id(last) : d.next_id();
            scene::Command create = scene::cmd_create("Dry Basin " + std::to_string(i + 1), scene::LocalId{}, 0xFFFFFFFFu, id);
            create.stable = std::max<std::uint64_t>(core::xxh64(files[i].data(), files[i].size(), core::xxh64(s.active()->name.data(), s.active()->name.size())), 1);
            batch.push_back(create);
            scene::Transform tr;
            tr.position = middle;
            batch.push_back(scene::cmd_set_component(id, "Transform", component_value("Transform", tr)));
        }
        batch.push_back(scene::cmd_set_component(id, "WaterExcluder", component_value("WaterExcluder", x)));
        made.push_back(id);
        dry_area += b.area;
        deepest = std::max(deepest, b.depth);
    }
    const scene::Result applied = s.apply(scene::cmd_batch(std::move(batch)));
    if (!applied.ok) return CommandResult::fail(applied.reason);
    s.join_undo(mark);
    Array ids, names;
    for (const scene::LocalId m : all ? s.select_created(made) : made) ids.emplace_back(Value(s.landed(m).id.str()));
    for (const std::string& f : files) names.emplace_back(Value("assets/" + f));
    return CommandResult::success(Value(Object{{"volumes", whole(made.size())}, {"area_m2", Value(dry_area)}, {"deepest_m", Value(deepest)}, {"level", Value(static_cast<double>(level))}, {"ids", Value(std::move(ids))}, {"masks", Value(std::move(names))}}));
}

CommandResult excluder_mask(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"level", "grow", "min_area"}, error)) return CommandResult::fail(error);
    TerrainSubject at;
    if (!terrain_subject(s, at, error)) return CommandResult::fail(error);
    if (s.assets() == nullptr) return CommandResult::fail("the project's asset database did not open");
    const bool all = a.flag("all");
    double area[4] = {0, 0, 0, 0};
    const Got got_area = vector_arg(a.get("area"), area, 4);
    if (got_area == Got::Bad || (got_area == Got::Ok && !(area[2] > area[0] && area[3] > area[1]))) return CommandResult::fail("area: [x0, z0, x1, z1] in metres, the first corner below the second");
    if (got_area == Got::Ok && !all) return CommandResult::fail("area goes with all=true; without it the volume's own box says where");
    if (all) s.set_active(at.world->name);  // the world's own volumes: a hollow far from every loaded cell stays dry too
    const scene::Document& d = *s.active()->doc;
    scene::LocalId id;
    wa::WaterExcluder x;
    scene::Mat4 pose;
    if (!all) {
        id = id_arg(s, a);
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no entity " + id.str());
        if (component(*e, "WaterExcluder") == nullptr) return CommandResult::fail("entity " + id.str() + " has no WaterExcluder: run water.excluder.add with a box around the ground first, or pass all=true");
        read_component(*e, "WaterExcluder", x);
        pose = prefab_world_matrix(s, d, id);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                if (std::fabs(pose.at(r, c) - (r == c ? 1.0f : 0.0f)) > 1e-4f) return CommandResult::fail("a mask from the ground lies along the world's axes: take the entity's rotation and scale away");
        for (int k = 0; k < 2; ++k) {
            const double middle = static_cast<double>(pose.at(k * 2, 3)) + static_cast<double>(k == 0 ? x.center.x : x.center.z), half = static_cast<double>(k == 0 ? x.size.x : x.size.z) / 2;
            area[k] = middle - half;
            area[k + 2] = middle + half;
        }
    } else if (got_area == Got::Absent) {
        const scene::WorldGrid& g = at.doc().grid();
        area[0] = static_cast<double>(g.origin_x);
        area[1] = static_cast<double>(g.origin_z);
        area[2] = area[0] + static_cast<double>(g.cell) * g.count_x;
        area[3] = area[1] + static_cast<double>(g.cell) * g.count_z;
    }
    float level = 0;
    if (a.get("level") != nullptr) level = static_cast<float>(a.num("level"));
    else if (!sea_level(s, &at.doc(), level)) return CommandResult::fail("no Ocean in the open documents: pass level");
    wa::GroundGrid ground;
    if (!ground_over(at, area, ground, error)) return CommandResult::fail(error);
    wa::BasinOptions options;
    options.level = static_cast<double>(level);
    options.grow = std::clamp(a.num("grow", options.grow), 0.0, 200.0);
    options.min_area = std::clamp(a.num("min_area", options.min_area), 0.0, 1e9);
    options.open = a.flag("open");
    std::vector<wa::Basin> basins;
    if (all) {
        if (!wa::find_basins(ground, options, basins, error)) return CommandResult::fail(error);
        if (basins.empty()) return CommandResult::fail("no ground below " + std::to_string(level) + " m enclosed by higher ground");
        if (basins.size() > wa::DryVolumes::kMaxVolumes) return CommandResult::fail(std::to_string(basins.size()) + " basins, at most " + std::to_string(wa::DryVolumes::kMaxVolumes) + ": raise min_area");
    } else {
        wa::Basin one;
        if (!wa::merge_basins(ground, options, one, error)) return CommandResult::fail(error + "; ground that reaches the box's edge counts with open=true");
        basins.push_back(std::move(one));
    }
    // the masks as files, then the volumes that name them: one step of undo
    std::string folder = a.str("folder", "water/masks");
    while (folder.ends_with('/')) folder.pop_back();
    if (folder.empty() || folder.starts_with('/') || folder.find("..") != std::string::npos) return CommandResult::fail("folder: a folder below assets/");
    FilePlan plan(all ? "Dry volumes from the ground" : "Dry mask from the ground");
    const std::vector<std::string> files = mask_files(folder, basins, all ? std::string() : id.str());
    std::size_t written = 0;
    for (std::size_t i = 0; i < basins.size(); ++i) {
        const std::string png = mask_png(basins[i]);
        std::string full, outside;
        if (!s.project()->resolved_root()->inside("assets/" + files[i], full, outside)) return CommandResult::fail(outside);
        std::vector<std::uint8_t> old;
        const bool there = platform::read_file(full, old);
        if (there && old.size() == png.size() && std::equal(old.begin(), old.end(), png.begin(), [](std::uint8_t p, char q) { return p == static_cast<std::uint8_t>(q); })) continue;
        plan.write("assets/" + files[i], png, there ? std::optional<core::ContentHash>(core::content_hash(old)) : std::nullopt);
        ++written;
    }
    const std::string home = s.active()->name;
    const std::array<double, 4> over{area[0], area[1], area[2], area[3]};
    const std::size_t mark = s.undo_mark();
    const auto land = [home, over, basins = std::move(basins), files, folder, all, id, x, pose, level, written, mark](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        if (to.active() == nullptr || to.active()->name != home) return CommandResult::fail(home + " is no longer the active scene; the masks are in assets/" + folder);
        if (!all && to.active()->doc->find(id) == nullptr) return CommandResult::fail("no entity " + id.str());
        return land_masks(to, over, basins, files, folder, all, id, x, pose, level, written > 0 && to.undo_mark() != mark + 1 ? to.undo_mark() - 1 : mark);
    };
    if (written == 0) { scene::Result there; there.ok = true; return land(s, there); }
    plan.with(scanned_state(s, plan));
    return files_first(s, a.command, a, std::move(plan), land);
}

// the open project's meshes and masks, read anew when their files change
void bind_dry(Session& s) {
    wa::set_dry_binder([&s](std::span<const wa::DryAsset> wanted) {
        const auto hold = s.asset_lock();
        if (s.assets() != nullptr) (void)wa::bind_dry_assets(*s.assets(), wanted);
    });
}
void release_dry(Session&) { wa::set_dry_binder({}); }
void dry_assets_changed(Session& s, std::span<const assets::ChangeEvent> events) {
    if (std::any_of(events.begin(), events.end(), [](const auto& event) { return event.path.ends_with(".jageflow") || event.path.ends_with(".bank.json"); })) {
        if (auto* mirror = find_edit_mirror(s)) mirror->refresh_scene_files();
    }
    for (const assets::ChangeEvent& e : events) {
        wa::forget_dry_asset(e.id.value);
        wa::forget_surf_exposure(e.id.value);
        if (const auto record = s.assets()->find(e.id); record != nullptr) for (const assets::SubAsset& sub : record->subassets) wa::forget_dry_asset(sub.id.value);
    }
}

// the Inspector's button: a volume of a world with terrain
bool hull_action(Session&, std::string_view entity, const Value&, Value& out) {
    out = Value(Object{{"id", Value(std::string(entity))}, {"shape", Value("Mesh")}});
    return true;
}

bool mask_action(Session& s, std::string_view entity, const Value&, Value& out) {
    TerrainSubject at;
    std::string error;
    if (!terrain_subject(s, at, error)) return false;
    out = Value(Object{{"id", Value(std::string(entity))}});
    return true;
}

// ---- buoyant.add -------------------------------------------------------------------------------------------------------------

CommandResult buoyant_add(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"points", "density", "roll_limit", "mass", "fill"}, error)) return CommandResult::fail(error);
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    const double n = a.num("points", 6);
    if (n != 4 && n != 6 && n != 8) return CommandResult::fail("points: 4, 6 or 8");
    // the hull: the collider's box, else what the entity draws, else a unit box
    double size[3] = {1, 1, 1};
    std::vector<scene::Command> batch;
    const std::map<std::string, Value> shown = prefab_effective_root_components(s, *e);
    if (const auto held = shown.find("Collider"); held != shown.end()) (void)vector_arg(held->second.find("size"), size, 3);
    else {
        (void)fitted_size(*e, size);
        batch.push_back(scene::cmd_set_component(id, "Collider", Value(Object{{"shape", Value("Box")}, {"size", vec({static_cast<float>(size[0]), static_cast<float>(size[1]), static_cast<float>(size[2])})}})));
    }
    if (!shown.contains("RigidBody")) batch.push_back(scene::cmd_set_component(id, "RigidBody", Value(Object{{"motion", Value("Dynamic")}, {"mass", Value(a.num("mass", 0))}})));
    if (!shown.contains("Transform")) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
    wa::Buoyant b;
    if (component(*e, "Buoyant") != nullptr) read_component(*e, "Buoyant", b);
    b.points.clear();
    const float x = static_cast<float>(size[0]) * 0.3f, y = static_cast<float>(size[1]) * 0.25f, z = static_cast<float>(size[2]) * 0.35f;
    // spheres whose volumes add up to `fill` of the hull's box: a hull floats with about that share under water at its density
    const double fill = std::clamp(a.num("fill", 0.6), 0.05, 1.0);
    const double volume = size[0] * size[1] * size[2] * fill;
    const auto radius = static_cast<float>(core::detmath::cbrt(volume / n * 3.0 / (4.0 * 3.14159265358979323846)));
    if (n == 8) {
        for (const float px : {-x, x}) for (const float py : {-y, y}) for (const float pz : {-z, z}) b.points.push_back(wa::BuoyancyPoint{{px, py, pz}, radius});
    } else {
        const std::vector<float> along = n == 6 ? std::vector<float>{-z, 0, z} : std::vector<float>{-z, z};
        for (const float pz : along) for (const float px : {-x, x}) b.points.push_back(wa::BuoyancyPoint{{px, -y, pz}, radius});
    }
    if (a.get("density") != nullptr) b.density = fnum(a, "density", b.density, 1, 20000);
    if (a.get("roll_limit") != nullptr) b.roll_limit = fnum(a, "roll_limit", b.roll_limit, 0, 180);
    batch.push_back(scene::cmd_set_component(id, "Buoyant", component_value("Buoyant", b)));
    return commit(s, id, std::move(batch), Object{{"points", whole(b.points.size())}, {"radius", Value(static_cast<double>(radius))}});
}

// ---- weather.set, snow.set, wetness.set and sky.set --------------------------------------------------------------------------------------

Object snow_values(const wt::Snow& s) {
    return Object{{"amount", Value(static_cast<double>(s.amount))}, {"height", Value(static_cast<double>(s.height))}, {"height_band", Value(static_cast<double>(s.height_band))},
                  {"slope", Value(static_cast<double>(s.slope))}, {"wind_direction", Value(static_cast<double>(s.wind_direction))}};
}

Object wetness_values(const wt::Wetness& w) {
    return Object{{"level", Value(static_cast<double>(w.level))}, {"water", Value(static_cast<double>(w.water))}, {"puddles", Value(static_cast<double>(w.puddles))}, {"drying", Value(static_cast<double>(w.drying))}};
}
// The world's wetness: the first that stands on no weather zone
scene::LocalId world_wetness(const scene::Document& d) {
    for (const scene::LocalId id : d.all()) if (const scene::Entity* e = d.find(id); e->components.contains("Wetness") && !e->components.contains("WeatherZone")) return id;
    return {};
}

// What a Weather draws in a scene without a Sky.
constexpr std::string_view no_sky_line(wt::FogSource fog) {
    return fog == wt::FogSource::Environment ? "Clouds need a Sky, and this scene has none. The Weather draws its rain, and the fog is the Environment's"
                                             : "Clouds and mist need a Sky, and this scene has none. The Weather draws its rain and a haze in the scene's own light";
}
// The world's Weather: the running one in Play, else the active document's.
wt::FogSource fog_source_of(Session& s) {
    wt::Weather w;
    if (s.playing() && s.world() != nullptr) {
        if (const wt::Weather* live = wt::find_weather(*s.world()); live != nullptr) w = *live;
    } else if (const OpenDocument* d = s.active(); d != nullptr && d->doc != nullptr) {
        if (const scene::LocalId id = first_with(*d->doc, "Weather"); id.valid()) read_component(*d->doc->find(id), "Weather", w);
    }
    return w.fog_source;
}

// A Sky in the document or in a prefab it places; an environment region brings a sky of its own.
bool holds_sky(const scene::Document& doc, const scene::PrefabLoader& load, std::set<std::string, std::less<>>& seen) {
    if (doc.singletons().contains("Sky")) return true;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        if (e->components.contains("Sky") || e->components.contains("EnvironmentRegion")) return true;
        if (e->prefab == nullptr || !seen.insert(e->prefab->path).second) continue;
        if (const scene::Document* placed = load(e->prefab->path); placed != nullptr && holds_sky(*placed, load, seen)) return true;
    }
    return false;
}

CommandResult weather_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"wind_speed", "wind_direction", "rain", "fog_density", "fog_layer_density", "fog_layer_height", "fog_layer_albedo", "cloud_coverage", "cloud_type", "cloud_light", "sun_light_scale", "gustiness", "gust_size", "gust_shelter", "cloud_altitude", "target_altitude", "cloud_thickness", "cloud_day_rise", "cloud_spread", "cloud_terrain", "cloud_peaks", "second_coverage", "second_density", "second_altitude", "second_thickness", "second_type", "mist", "mist_density", "mist_height", "mist_start", "mist_gather", "mist_patches", "mist_patch_size", "mist_softness", "transition_seconds", "transition_start"}, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Target t;
    if (!target_of(s, a, "Weather", "Weather", t, batch, error)) return CommandResult::fail(error);
    wt::Weather w;
    if (!t.created) read_component(*s.active()->doc->find(t.id), "Weather", w);
    if (!enum_arg(a, "preset", kWeathers, w.preset, error) || !enum_arg(a, "target", kWeathers, w.target, error) || !enum_arg(a, "cloud_tier", kCloudTiers, w.cloud_tier, error) ||
        !enum_arg(a, "tier", kTiers, w.tier, error) || !enum_arg(a, "sun_shadow", kSunShadows, w.sun_shadow, error) ||
        !enum_arg(a, "cloud_shading", kCloudShadings, w.cloud_shading, error) || !enum_arg(a, "cloud_form", kCloudForms, w.cloud_form, error) ||
        !enum_arg(a, "cloud_altitude_above", kCloudHeights, w.cloud_altitude_above, error) ||
        !enum_arg(a, "rain_source", kRainSources, w.rain_source, error) || !enum_arg(a, "fog_source", kFogSources, w.fog_source, error)) return CommandResult::fail(error);
    if (a.get("wind_speed") != nullptr) w.wind_speed = fnum(a, "wind_speed", w.wind_speed, 0, 60);
    if (a.get("gustiness") != nullptr) w.gustiness = fnum(a, "gustiness", w.gustiness, 0, 1);
    if (a.get("gust_size") != nullptr) w.gust_size = fnum(a, "gust_size", w.gust_size, 2, 1000);
    if (a.get("gust_shelter") != nullptr) w.gust_shelter = fnum(a, "gust_shelter", w.gust_shelter, 0, 1);
    if (a.get("cloud_light") != nullptr) w.cloud_light = fnum(a, "cloud_light", w.cloud_light, 0, 4);
    if (a.get("sun_light_scale") != nullptr) w.sun_light_scale = fnum(a, "sun_light_scale", w.sun_light_scale, 0, 4);
    std::vector<std::string_view> settings;
    for (const wt::MistSetting& m : wt::mist_settings()) settings.push_back(m.name);
    std::size_t setting = settings.size();
    if (!enum_arg(a, "mist_setting", settings, setting, error)) return CommandResult::fail(error);
    if (setting < settings.size()) wt::set_mist(w, wt::mist_settings()[setting]);
    const auto mist = [&](const char* key, float& out, float lo, float hi) { if (a.get(key) != nullptr) out = fnum(a, key, out, lo, hi); };
    mist("mist", w.mist, 0, 1);
    mist("mist_density", w.mist_density, 0, 0.2f);
    mist("mist_height", w.mist_height, 1, 500);
    mist("mist_start", w.mist_start, -100, 500);
    mist("mist_gather", w.mist_gather, 0, 1);
    mist("mist_patches", w.mist_patches, 0, 1);
    mist("mist_patch_size", w.mist_patch_size, 10, 5000);
    mist("mist_softness", w.mist_softness, 0, 1);
    if (a.get("wind_direction") != nullptr) w.wind_direction = fnum(a, "wind_direction", w.wind_direction, -360, 360);
    if (a.get("rain") != nullptr) w.rain = fnum(a, "rain", w.rain, 0, 1);
    if (a.get("fog_density") != nullptr) w.fog_density = fnum(a, "fog_density", w.fog_density, 0, 0.1f);
    if (a.get("fog_layer_density") != nullptr) {
        w.fog_layer_density = fnum(a, "fog_layer_density", w.fog_layer_density, 0, 0.1f);
        if (a.get("preset") == nullptr) w.preset = wt::WeatherPreset::Custom;  // a preset has no layer: as a zone's values, the layer makes it Custom unless the preset is named
    }
    if (a.get("fog_layer_height") != nullptr) w.fog_layer_height = fnum(a, "fog_layer_height", w.fog_layer_height, 1, 5000);
    if (a.get("fog_layer_albedo") != nullptr) w.fog_layer_albedo = fnum(a, "fog_layer_albedo", w.fog_layer_albedo, 0, 1);
    if (a.get("cloud_coverage") != nullptr) w.cloud_coverage = fnum(a, "cloud_coverage", w.cloud_coverage, 0, 1);
    if (a.get("cloud_type") != nullptr) w.cloud_type = fnum(a, "cloud_type", w.cloud_type, 0, 1);
    if (a.get("cloud_altitude") != nullptr) w.cloud_altitude = fnum(a, "cloud_altitude", w.cloud_altitude, 0, 20000);
    if (a.get("target_altitude") != nullptr) w.target_altitude = fnum(a, "target_altitude", w.target_altitude, -1, 20000);
    if (a.get("cloud_thickness") != nullptr) w.cloud_thickness = fnum(a, "cloud_thickness", w.cloud_thickness, 10, 10000);
    if (a.get("cloud_day_rise") != nullptr) w.cloud_day_rise = fnum(a, "cloud_day_rise", w.cloud_day_rise, 0, 5000);
    if (a.get("cloud_spread") != nullptr) w.cloud_spread = fnum(a, "cloud_spread", w.cloud_spread, 0, 5000);
    if (a.get("cloud_terrain") != nullptr) w.cloud_terrain = fnum(a, "cloud_terrain", w.cloud_terrain, 0, 1);
    if (a.get("cloud_peaks") != nullptr) w.cloud_peaks = fnum(a, "cloud_peaks", w.cloud_peaks, 0, 1);
    if (a.get("second_coverage") != nullptr) w.second_coverage = fnum(a, "second_coverage", w.second_coverage, 0, 1);
    if (a.get("second_density") != nullptr) w.second_density = fnum(a, "second_density", w.second_density, 0, 1);
    if (a.get("second_altitude") != nullptr) w.second_altitude = fnum(a, "second_altitude", w.second_altitude, 0, 20000);
    if (a.get("second_thickness") != nullptr) w.second_thickness = fnum(a, "second_thickness", w.second_thickness, 10, 10000);
    if (a.get("second_type") != nullptr) w.second_type = fnum(a, "second_type", w.second_type, 0, 1);
    if (a.get("transition_seconds") != nullptr) w.transition_seconds = fnum(a, "transition_seconds", w.transition_seconds, 0, 86400);
    if (a.get("transition_start") != nullptr) w.transition_start = static_cast<std::uint64_t>(std::clamp(a.num("transition_start"), 0.0, 9007199254740992.0));
    batch.push_back(scene::cmd_set_component(t.id, "Weather", component_value("Weather", w)));
    const wt::ResolvedWeather r0 = wt::resolve(w, w.transition_start, 30);
    CommandResult r = commit(s, t.id, std::move(batch), Object{{"wind_speed", Value(static_cast<double>(r0.wind_speed))}, {"rain", Value(static_cast<double>(r0.rain))}, {"cloud_coverage", Value(static_cast<double>(r0.cloud_coverage))},
                                                                {"cloud_type", Value(static_cast<double>(r0.cloud_type))}, {"cloud_altitude", Value(static_cast<double>(r0.cloud_altitude))}, {"cloud_terrain", Value(static_cast<double>(r0.cloud_terrain))},
                                                                {"cloud_peaks", Value(static_cast<double>(r0.cloud_peaks))}, {"fog_layer_density", Value(static_cast<double>(r0.fog_layer_density))}, {"fog_layer_height", Value(static_cast<double>(r0.fog_layer_height))},
                                                                {"sun_light_scale", Value(static_cast<double>(r0.sun_light_scale))}, {"mist", Value(static_cast<double>(r0.mist))},
                                                                {"rain_falls", Value(std::string(!(r0.rain > 0) ? "nowhere" : wt::rain_even(r0) >= r0.rain ? "everywhere" : "under the clouds that rain"))}});
    if (r.ok && !live_world_has_sky(s) && documents_lack_sky(s)) r.value.set("warning", Value(std::string(no_sky_line(w.fog_source)) + (s.playing() ? "" : ". Set Sky (sky.set) adds a Sky")));
    record_ids(r, a, t);
    return r;
}

// the inspector's buttons on the world's weather, one for each of the mist's ready settings
template <std::size_t Setting> bool mist_action(Session& s, std::string_view entity, const Value&, Value& out) {
    if (s.active() == nullptr || first_with(*s.active()->doc, "Weather") != scene::LocalId::parse(entity)) return false;
    out = Value(Object{{"mist_setting", Value(std::string(wt::mist_settings()[Setting].name))}});
    return true;
}

CommandResult snow_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"amount", "height", "height_band", "slope", "wind_direction"}, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Target t;
    if (!target_of(s, a, "Snow", "Snow", t, batch, error)) return CommandResult::fail(error);
    const scene::Document& d = *s.active()->doc;
    wt::Snow snow;
    if (!t.created) read_component(*d.find(t.id), "Snow", snow);
    else if (const scene::LocalId wid = first_with(d, "Weather"); wid.valid()) {
        // new snow fell in the world's wind
        wt::Weather w;
        read_component(*d.find(wid), "Weather", w);
        snow.wind_direction = w.wind_direction;
    }
    if (a.get("amount") != nullptr) snow.amount = fnum(a, "amount", snow.amount, 0, 1);
    if (a.get("height") != nullptr) snow.height = fnum(a, "height", snow.height, -100000, 100000);
    if (a.get("height_band") != nullptr) snow.height_band = fnum(a, "height_band", snow.height_band, 0, 100000);
    if (a.get("slope") != nullptr) snow.slope = fnum(a, "slope", snow.slope, 10, 90);
    if (a.get("wind_direction") != nullptr) snow.wind_direction = fnum(a, "wind_direction", snow.wind_direction, -360, 360);
    batch.push_back(scene::cmd_set_component(t.id, "Snow", component_value("Snow", snow)));
    CommandResult r = commit(s, t.id, std::move(batch), snow_values(snow));
    record_ids(r, a, t);
    return r;
}

CommandResult wetness_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"level", "water", "puddles", "drying"}, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Target t;
    const scene::Document& d = *s.active()->doc;
    if (const std::string zone = a.str("zone"); !zone.empty()) {
        t.id = scene::LocalId::parse(zone);
        const scene::Entity* e = t.id.valid() ? d.find(t.id) : nullptr;
        if (e == nullptr || !e->components.contains("WeatherZone")) return CommandResult::fail("zone: " + zone + " is no weather zone");
    } else if (t.id = world_wetness(d); !t.id.valid() && !new_target(d, a, "Wetness", t, batch, error)) return CommandResult::fail(error);
    wt::Wetness wet;
    if (!t.created && d.find(t.id)->components.contains("Wetness")) read_component(*d.find(t.id), "Wetness", wet);
    if (a.get("level") != nullptr) wet.level = fnum(a, "level", wet.level, 0, 1);
    if (a.get("water") != nullptr) wet.water = fnum(a, "water", wet.water, 0, 1);
    if (a.get("puddles") != nullptr) wet.puddles = fnum(a, "puddles", wet.puddles, 0, 1);
    if (a.get("drying") != nullptr) wet.drying = fnum(a, "drying", wet.drying, 0, 100);
    batch.push_back(scene::cmd_set_component(t.id, "Wetness", component_value("Wetness", wet)));
    CommandResult r = commit(s, t.id, std::move(batch), wetness_values(wet));
    record_ids(r, a, t);
    return r;
}

CommandResult sky_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"time_of_day", "day_length_minutes", "latitude", "day_of_year", "north_degrees", "sun_azimuth", "sun_peak_elevation", "exposure_ev100", "turbidity", "rayleigh", "ozone", "aerosol_height", "aerosol_anisotropy", "aerosol_albedo", "moon_phase", "airglow", "milky_way", "moon_angular_diameter", "moon_disc", "moon_disc_white", "moon_sky"}, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Target t;
    if (!target_of(s, a, "Sky", "Sky", t, batch, error)) return CommandResult::fail(error);
    wt::Sky sky;
    if (!t.created) read_component(*s.active()->doc->find(t.id), "Sky", sky);
    if (a.get("time_of_day") != nullptr) sky.time_of_day = static_cast<float>(std::fmod(std::fmod(a.num("time_of_day"), 24.0) + 24.0, 24.0));
    if (a.get("day_length_minutes") != nullptr) sky.day_length_minutes = fnum(a, "day_length_minutes", sky.day_length_minutes, 0, 100000);
    sky.sun_by_location = a.flag("sun_by_location", sky.sun_by_location);
    sky.mirror_east = a.flag("mirror_east", sky.mirror_east);
    if (a.get("latitude") != nullptr) sky.latitude = fnum(a, "latitude", sky.latitude, -90, 90);
    if (a.get("north_degrees") != nullptr) sky.north_degrees = fnum(a, "north_degrees", sky.north_degrees, -360, 360);
    if (a.get("day_of_year") != nullptr) {
        const double day = a.num("day_of_year");
        if (std::trunc(day) != day) return CommandResult::fail("day_of_year takes a whole day from 1 to 365");
        sky.day_of_year = static_cast<std::int32_t>(std::clamp(day, 1.0, 365.0));
    }
    if (!sky.sun_by_location && a.get("sun_azimuth") != nullptr) sky.sun_azimuth = fnum(a, "sun_azimuth", sky.sun_azimuth, -360, 360);
    if (!sky.sun_by_location && a.get("sun_peak_elevation") != nullptr) sky.sun_peak_elevation = fnum(a, "sun_peak_elevation", sky.sun_peak_elevation, 0, 90);
    if (a.get("exposure_ev100") != nullptr) sky.exposure_ev100 = fnum(a, "exposure_ev100", sky.exposure_ev100, -10, 20);
    if (a.get("turbidity") != nullptr) sky.turbidity = fnum(a, "turbidity", sky.turbidity, 0, 20);
    if (a.get("rayleigh") != nullptr) sky.rayleigh = fnum(a, "rayleigh", sky.rayleigh, 0, 10);
    if (a.get("ozone") != nullptr) sky.ozone = fnum(a, "ozone", sky.ozone, 0, 10);
    if (a.get("aerosol_height") != nullptr) sky.aerosol_height = fnum(a, "aerosol_height", sky.aerosol_height, 100, 20000);
    if (a.get("aerosol_anisotropy") != nullptr) sky.aerosol_anisotropy = fnum(a, "aerosol_anisotropy", sky.aerosol_anisotropy, 0, 0.95f);
    if (a.get("aerosol_albedo") != nullptr) sky.aerosol_albedo = fnum(a, "aerosol_albedo", sky.aerosol_albedo, 0, 1);
    if (a.get("moon_phase") != nullptr) sky.moon_phase = fnum(a, "moon_phase", sky.moon_phase, 0, 1);
    if (a.get("night_sky") != nullptr) sky.night_sky = a.flag("night_sky", sky.night_sky);
    if (a.get("airglow") != nullptr) sky.airglow = fnum(a, "airglow", sky.airglow, 0, 0.01f);
    if (a.get("milky_way") != nullptr) sky.milky_way = fnum(a, "milky_way", sky.milky_way, 0, 10);
    // the moon apart from its light (manual 38): its disc's size, luminance and face, and its share of the sky
    if (a.get("moon_angular_diameter") != nullptr) sky.moon_angular_diameter = fnum(a, "moon_angular_diameter", sky.moon_angular_diameter, 0, 20);
    if (a.get("moon_disc") != nullptr) sky.moon_disc = fnum(a, "moon_disc", sky.moon_disc, 0, 4);
    if (a.get("moon_disc_white") != nullptr) sky.moon_disc_white = fnum(a, "moon_disc_white", sky.moon_disc_white, 0, 64);
    if (a.get("moon_sky") != nullptr) sky.moon_sky = fnum(a, "moon_sky", sky.moon_sky, 0, 1);
    if (a.get("moon_face") != nullptr) {
        sky.moon_face.id = 0;
        if (!a.str("moon_face").empty() && !dry_asset_arg(s, a.str("moon_face"), false, sky.moon_face.id, error)) return CommandResult::fail("moon_face: " + error);
    }
    double tint[3] = {};
    const Got got_tint = vector_arg(a.get("aerosol_tint"), tint, 3);
    if (got_tint == Got::Bad) return CommandResult::fail("aerosol_tint: [r, g, b] of numbers");
    if (got_tint == Got::Ok) sky.aerosol_tint = {static_cast<float>(std::clamp(tint[0], 0.0, 4.0)), static_cast<float>(std::clamp(tint[1], 0.0, 4.0)), static_cast<float>(std::clamp(tint[2], 0.0, 4.0)), 1};
    Value v = component_value("Sky", sky);
    // the sun: the light named, else the document's first directional light
    const scene::Document& d = *s.active()->doc;
    scene::LocalId sun = a.str("sun").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("sun"));
    if (!a.str("sun").empty() && (d.find(sun) == nullptr || component(*d.find(sun), "Light") == nullptr)) return CommandResult::fail("sun: " + a.str("sun") + " is not an entity with a Light");
    if (!sun.valid() && t.created) {
        for (const scene::LocalId id : d.all()) {
            const Value* l = component(*d.find(id), "Light");
            const Value* kind = l != nullptr ? l->find("kind") : nullptr;
            if (kind != nullptr && kind->type() == Type::String && kind->as_string() == "Directional") { sun = id; break; }
        }
    }
    if (sun.valid()) for (auto& [k, f] : v.as_object()) if (k == "sun") f = Value(sun.str());
    const Value* aimed = v.find("sun");
    const std::string light_id = aimed != nullptr && aimed->type() == Type::String ? aimed->as_string() : std::string();
    batch.push_back(scene::cmd_set_component(t.id, "Sky", std::move(v)));
    const wt::Vec3 dir = wt::sun_direction(sky, static_cast<double>(sky.time_of_day));
    const wt::Daylight day = wt::daylight(sky);
    CommandResult r = commit(s, t.id, std::move(batch), Object{{"time_of_day", Value(static_cast<double>(sky.time_of_day))},
        {"daylight", Value(std::string(day.name()))}, {"sunrise", Value(day.sunrise)}, {"noon_height", Value(day.noon_height)}, {"sunset", Value(day.sunset)},
        {"sun_direction", vec(dir)}, {"sun", Value(light_id)}});
    record_ids(r, a, t);
    return r;
}

// ---- weather.zone.add and weather.zone.set -----------------------------------------------------------------------------------

// a zone's fields from the arguments: any of the weather's values without a preset makes the zone Custom
bool zone_args(const CommandArgs& a, wt::WeatherZone& z, std::string& error) {
    if (!finite_args(a, {"radius", "blend", "priority", "wind_speed", "wind_direction", "gustiness", "rain", "fog_density", "fog_layer_density", "cloud_coverage", "cloud_density", "cirrus", "sun_light_scale", "cloud_altitude", "target_altitude", "cloud_terrain", "cloud_peaks", "mist", "mist_patches", "mist_patch_size", "transition_seconds", "transition_start"}, error)) return false;
    if (!enum_arg(a, "shape", kZoneShapes, z.shape, error) || !enum_arg(a, "target", kWeathers, z.target, error)) return false;
    double size[3];
    const Got got = vector_arg(a.get("size"), size, 3);
    if (got == Got::Bad) { error = "size: [x, y, z] in metres"; return false; }
    if (got == Got::Ok) z.size = {static_cast<float>(std::clamp(size[0], 0.1, 1e6)), static_cast<float>(std::clamp(size[1], 0.1, 1e6)), static_cast<float>(std::clamp(size[2], 0.1, 1e6))};
    if (a.get("radius") != nullptr) z.radius = fnum(a, "radius", z.radius, 0.1f, 100000);
    if (a.get("blend") != nullptr) z.blend = fnum(a, "blend", z.blend, 0, 10000);
    if (a.get("priority") != nullptr) z.priority = static_cast<std::int32_t>(jage::core::saturate_cast<long long>(std::round(std::clamp(a.num("priority"), -1000.0, 1000.0))));
    bool custom = false;
    const auto value = [&](const char* key, float& out, float lo, float hi) { if (a.get(key) != nullptr) { out = fnum(a, key, out, lo, hi); custom = true; } };
    value("wind_speed", z.wind_speed, 0, 60);
    value("gustiness", z.gustiness, 0, 1);
    value("rain", z.rain, 0, 1);
    value("fog_density", z.fog_density, 0, 0.1f);
    value("fog_layer_density", z.fog_layer_density, 0, 0.1f);
    value("cloud_coverage", z.cloud_coverage, 0, 1);
    value("cloud_density", z.cloud_density, 0, 1);
    value("cirrus", z.cirrus, 0, 1);
    if (a.get("wind_direction") != nullptr) z.wind_direction = fnum(a, "wind_direction", z.wind_direction, -360, 360);
    if (a.get("sun_light_scale") != nullptr) z.sun_light_scale = fnum(a, "sun_light_scale", z.sun_light_scale, 0, 4);
    if (a.get("cloud_altitude") != nullptr) z.cloud_altitude = fnum(a, "cloud_altitude", z.cloud_altitude, -1, 20000);
    if (a.get("target_altitude") != nullptr) z.target_altitude = fnum(a, "target_altitude", z.target_altitude, -1, 20000);
    if (a.get("cloud_terrain") != nullptr) z.cloud_terrain = fnum(a, "cloud_terrain", z.cloud_terrain, -1, 1);
    if (a.get("cloud_peaks") != nullptr) z.cloud_peaks = fnum(a, "cloud_peaks", z.cloud_peaks, -1, 1);
    if (a.get("mist") != nullptr) z.mist = fnum(a, "mist", z.mist, -1, 1);
    if (a.get("mist_patches") != nullptr) z.mist_patches = fnum(a, "mist_patches", z.mist_patches, 0, 1);
    if (a.get("mist_patch_size") != nullptr) z.mist_patch_size = fnum(a, "mist_patch_size", z.mist_patch_size, 10, 5000);
    if (a.get("preset") != nullptr) { if (!enum_arg(a, "preset", kWeathers, z.preset, error)) return false; }
    else if (custom) z.preset = wt::WeatherPreset::Custom;
    if (a.get("transition_seconds") != nullptr) z.transition_seconds = fnum(a, "transition_seconds", z.transition_seconds, 0, 86400);
    if (a.get("transition_start") != nullptr) z.transition_start = static_cast<std::uint64_t>(std::clamp(a.num("transition_start"), 0.0, 9007199254740992.0));
    return true;
}

// what a zone edit answers: the zone's own weather at its transition's start
Object zone_answer(const wt::WeatherZone& z, const wt::Weather& world) {
    const wt::ResolvedWeather r = wt::zone_weather(z, world, z.transition_start, 30);
    return Object{{"shape", Value(std::string(kZoneShapes[static_cast<std::size_t>(z.shape)]))}, {"wind_speed", Value(static_cast<double>(r.wind_speed))}, {"wind_direction", Value(static_cast<double>(r.wind_direction))},
                  {"rain", Value(static_cast<double>(r.rain))}, {"fog_density", Value(static_cast<double>(r.fog_density))}, {"fog_layer_density", Value(static_cast<double>(r.fog_layer_density))},
                  {"cloud_coverage", Value(static_cast<double>(r.cloud_coverage))}, {"cloud_altitude", Value(static_cast<double>(r.cloud_altitude))}, {"sun_light_scale", Value(static_cast<double>(r.sun_light_scale))}, {"mist", Value(static_cast<double>(r.mist))}};
}

// The distinct sea states of the world with zone `id` as `z`, at the scene's start and after every transition (60 Hz): past
// wa::kMaxSeas a zone's new state would read the world's sea, so the edit is refused with the reason.
std::string sea_limit(const scene::Document& d, scene::LocalId id, const wt::WeatherZone& z) {
    const scene::LocalId oid = first_with(d, "Ocean"), wid = first_with(d, "Weather");
    if (!oid.valid() || !wid.valid()) return {};
    wa::Ocean o;
    read_component(*d.find(oid), "Ocean", o);
    if (o.weather != wa::WeatherLink::Follow) return {};
    wt::Weather w;
    read_component(*d.find(wid), "Weather", w);
    std::vector<wt::WeatherZone> zones;
    bool replaced = false;
    for (const scene::LocalId e : d.all()) {
        const scene::Entity* en = d.find(e);
        if (en == nullptr || component(*en, "WeatherZone") == nullptr) continue;
        if (e == id) { zones.push_back(z); replaced = true; continue; }
        wt::WeatherZone other;
        read_component(*en, "WeatherZone", other);
        zones.push_back(other);
    }
    if (!replaced) zones.push_back(z);
    // the seas change only where a transition steps to its next stair: the first steps of every stair of the world's and each zone's
    std::vector<std::uint64_t> moments{0};
    const auto stairs = [&](std::uint64_t start, float seconds) {
        if (!(seconds > 0)) return;
        for (std::uint32_t k = 1; k <= wt::kTransitionSteps; ++k) {
            const auto at = start + jage::core::saturate_cast<std::uint64_t>(std::ceil(static_cast<double>(k) * 60.0 * static_cast<double>(seconds) / wt::kTransitionSteps));
            moments.push_back(at);
            moments.push_back(at + 1);
        }
    };
    stairs(w.transition_start, w.transition_seconds);
    for (const wt::WeatherZone& zz : zones) stairs(zz.transition_start, zz.transition_seconds);
    std::size_t most = 0;
    for (const std::uint64_t step : moments) {
        std::vector<wa::SeaState> seas{wa::sea_state(o, wt::resolve_quantized(w, step, 60))};
        for (const wt::WeatherZone& zz : zones) {
            const wa::SeaState st = wa::sea_state(o, wt::zone_weather(zz, w, step, 60, true));
            if (std::find(seas.begin(), seas.end(), st) == seas.end()) seas.push_back(st);
        }
        most = std::max(most, seas.size());
    }
    if (most <= wa::kMaxSeas) return {};
    return std::to_string(most) + " distinct sea states: a world holds " + std::to_string(wa::kMaxSeas) + " (its own and its zones'); give the zone the wind of the world or of another zone";
}

CommandResult zone_add(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    const scene::LocalId wid = first_with(d, "Weather");
    if (!wid.valid()) return CommandResult::fail("the scene has no Weather: a zone blends into the world's weather (weather.set first)");
    double pos[3] = {0, 0, 0};
    if (vector_arg(a.get("position"), pos, 3) == Got::Bad) return CommandResult::fail("position: [x, y, z]");
    wt::Weather w;
    read_component(*d.find(wid), "Weather", w);
    // a new zone starts as the world's weather (its preset's values and its transition); the values given make it differ
    const wt::ResolvedWeather base = wt::preset_weather(w.preset, w);
    wt::WeatherZone z;
    z.preset = w.preset;
    z.wind_speed = base.wind_speed; z.wind_direction = base.wind_direction; z.gustiness = base.gustiness;
    z.cloud_coverage = base.cloud_coverage; z.cloud_density = base.cloud_density; z.rain = base.rain; z.fog_density = base.fog_density; z.cirrus = base.cirrus;
    z.fog_layer_density = base.fog_layer_density;
    z.sun_light_scale = w.sun_light_scale;
    z.target = w.target;
    z.transition_seconds = w.transition_seconds;
    z.transition_start = w.transition_start;
    std::string error;
    if (!zone_args(a, z, error)) return CommandResult::fail(error);
    Target t;
    t.id = a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"));
    if (!t.id.valid() || d.find(t.id) != nullptr) return CommandResult::fail("entity: " + a.str("entity") + " is not a free local id");
    if (const std::string why = sea_limit(d, t.id, z); !why.empty()) return CommandResult::fail(why);
    t.stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
    t.created = true;
    std::vector<scene::Command> batch;
    scene::Command create = scene::cmd_create(a.str("name", "Weather Zone"), scene::LocalId{}, 0xFFFFFFFFu, t.id);
    create.stable = t.stable;
    batch.push_back(create);
    scene::Transform tr;
    tr.position = {static_cast<float>(pos[0]), static_cast<float>(pos[1]), static_cast<float>(pos[2])};
    batch.push_back(scene::cmd_set_component(t.id, "Transform", component_value("Transform", tr)));
    batch.push_back(scene::cmd_set_component(t.id, "WeatherZone", component_value("WeatherZone", z)));
    CommandResult r = commit(s, t.id, std::move(batch), zone_answer(z, w));
    record_ids(r, a, t);
    if (r.ok) select_made(s, r, t.id);
    return r;
}

CommandResult zone_set(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = d.find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    if (component(*e, "WeatherZone") == nullptr) return CommandResult::fail("entity " + id.str() + " has no WeatherZone (weather.zone.add makes one)");
    double pos[3];
    const Got got_pos = vector_arg(a.get("position"), pos, 3);
    if (got_pos == Got::Bad) return CommandResult::fail("position: [x, y, z]");
    wt::WeatherZone z;
    read_component(*e, "WeatherZone", z);
    std::string error;
    if (!zone_args(a, z, error)) return CommandResult::fail(error);
    if (const std::string why = sea_limit(d, id, z); !why.empty()) return CommandResult::fail(why);
    std::vector<scene::Command> batch;
    if (got_pos == Got::Ok) {
        scene::Transform tr;
        read_component(*e, "Transform", tr);
        tr.position = {static_cast<float>(pos[0]), static_cast<float>(pos[1]), static_cast<float>(pos[2])};
        batch.push_back(scene::cmd_set_component(id, "Transform", component_value("Transform", tr)));
    }
    batch.push_back(scene::cmd_set_component(id, "WeatherZone", component_value("WeatherZone", z)));
    wt::Weather w;
    if (const scene::LocalId wid = first_with(d, "Weather"); wid.valid()) read_component(*d.find(wid), "Weather", w);
    return commit(s, id, std::move(batch), zone_answer(z, w));
}

// ---- water.sample, weather.sample and water.info ------------------------------------------------------------------------------

// The active document instantiated into a world of its own, CSG results built: the water as play mode sees it.
struct BakeWorld {
    ecs::World world;
    scene::Document doc;
    scene::Instantiated inst;
    scene::PrefabCache prefabs;
    std::map<std::uint64_t, scene::LocalId> local_of;
    bool build(Session& s) {
        OpenDocument* d = s.active();
        if (d == nullptr) return false;
        if (s.project() == nullptr) return false;
        std::vector<scene::Issue> issues;
        (void)scene::expand_prefabs(*d->doc, scene::project_prefab_loader(*s.project(), prefabs), doc, issues, prefabs);
        wa::link_water_components();
        wt::link_weather_components();
        spline::link_spline_components();
        inst = scene::instantiate(doc, world);
        for (const auto& [id, e] : inst.entities) local_of[e.id()] = id;
        csg::update(world, true);
        return true;
    }
    ~BakeWorld() { spline::release(world); csg::release(world); }
};

struct CurrentBed {
    std::string directory;
    scene::WorldGrid grid;
    scene::WorldTerrain terrain;
};

struct CurrentBake {
    scene::LocalId id;
    std::uint64_t stamp = 0, stable = 0, assigned = 0;
    std::string file, full, error;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<DocumentWorld> doc;
    std::optional<CurrentBed> bed;
    std::optional<spline::SplineMouth> mouth;
    wa::Vec2 drift{};
    std::optional<wa::FlowPaint> paint;
    std::optional<wa::FlowField> supplied;
    std::optional<core::ContentHash> old;
    std::vector<std::uint8_t> bytes;
    float cell = 1;
    bool reset = false, identical = false;
    std::size_t cells = 0, drops = 0, strokes = 0;
};

wa::Vec2 lake_drift(Session& s, const scene::Document& doc, const spline::SplineMouth& mouth) {
    if (mouth.kind != spline::MouthKind::Lake || !mouth.target.id) return {};
    const auto velocity = [](const scene::Document& source, const scene::Entity& target) {
        wa::Water body;
        read_component(target, "Water", body);
        const auto m = scene::document_world_matrix(source, target.id);
        const float length = std::hypot(m.m[0], m.m[2]);
        if (length <= 0) return wa::Vec2{};
        return wa::Vec2{(body.flow.x * m.m[0] - body.flow.y * m.m[2]) / length, (body.flow.y * m.m[0] + body.flow.x * m.m[2]) / length};
    };
    if (mouth.target.id < (std::uint64_t{1} << 30)) {
        const auto* local = doc.find(scene::LocalId{static_cast<std::uint32_t>(mouth.target.id)});
        return local ? velocity(doc, *local) : wa::Vec2{};
    }
    for (const auto& source : s.documents()) {
        for (const auto id : source->doc->all()) {
            const auto* candidate = source->doc->find(id);
            if (candidate && candidate->stable == mouth.target.id) return velocity(*source->doc, *candidate);
        }
    }
    return {};
}

std::uint64_t flow_stamp(Session& s, const scene::Document& doc, scene::LocalId id, CurrentBake* bake = nullptr) {
    const auto* entity = doc.find(id);
    if (!entity) return 0;
    const auto matrix = scene::document_world_matrix(doc, id);
    std::uint64_t stamp = core::xxh64(matrix.m, sizeof matrix.m, 0);
    for (const char* type : {"Spline", "SplineSweep", "SplineCorridor"}) {
        if (const auto* v = component(*entity, type)) stamp = core::hash_combine(stamp, core::fnv1a64(core::json::write(*v)));
    }
    if (const auto* v = component(*entity, "SplineMouth")) {
        spline::SplineMouth mouth;
        read_component(*entity, "SplineMouth", mouth);
        const auto drift = lake_drift(s, doc, mouth);
        stamp = core::hash_combine(stamp, core::fnv1a64(core::json::write(*v)));
        stamp = core::xxh64(&drift, sizeof drift, stamp);
        if (bake) { bake->mouth = mouth; bake->drift = drift; }
    }
    wa::Water body;
    read_component(*entity, "Water", body);
    const float profile[] = {body.flow_speed, body.depth};
    return core::xxh64(profile, sizeof profile, stamp);
}

float ground_depth(const wa::GroundGrid& g, schema::Vec3 p, float fallback) {
    if (g.width < 2 || g.depth < 2 || !(g.spacing > 0)) return fallback;
    const double x = (static_cast<double>(p.x) - g.x) / g.spacing, z = (static_cast<double>(p.z) - g.z) / g.spacing;
    if (x < 0 || z < 0 || x > g.width - 1 || z > g.depth - 1) return fallback;
    const auto ix = std::min(static_cast<std::uint32_t>(x), g.width - 2), iz = std::min(static_cast<std::uint32_t>(z), g.depth - 2);
    const auto row = [&](std::uint32_t r) {
        const auto i = std::size_t{r} * g.width + ix;
        return std::lerp(g.heights[i], g.heights[i + 1], static_cast<float>(x - ix));
    };
    return p.y - std::lerp(row(iz), row(iz + 1), static_cast<float>(z - iz));
}

bool authored_sections(CurrentBake& bake, ecs::Entity entity, const spline::SplineCorridor& corridor,
                       const spline::SplineSweep& sweep, std::vector<wa::RiverSection>& sections) {
    auto& world = bake.doc->world;
    const auto* curve = spline::curve_of(world, entity);
    if (!curve) { bake.error = "the river corridor has no curve"; return false; }
    const auto centreline = spline::corridor_centreline(*curve, corridor, &sweep);
    if (centreline.empty()) { bake.error = "the river corridor has no samples"; return false; }
    const auto drops = spline::corridor_drops(*curve, corridor, &sweep);
    const double from = std::max(centreline.front().distance, static_cast<double>(sweep.start));
    const double to = sweep.end > sweep.start ? std::min(centreline.back().distance, static_cast<double>(sweep.end)) : centreline.back().distance;
    const auto transform = scene::world_matrix(world, entity);
    const double profile = spline::profile_span(spline::sweep_params(sweep));
    const auto place = [&](double x, double y, double z) {
        return transform.transform_point({static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
    };
    std::size_t next = 0;
    for (std::size_t i = 0; i < centreline.size(); ++i) {
        const auto& row = centreline[i];
        const auto& p = row.position;
        const double at = row.distance;
        if (at < from || at > to) continue;
        if (at == from && i + 1 < centreline.size() && centreline[i + 1].distance == at) continue;
        const bool same = i && centreline[i - 1].distance == at && at > from;
        if (same && at == to) continue;
        if (same && p.y == centreline[i - 1].position.y && row.section.depth == centreline[i - 1].section.depth) continue;
        const auto dir = curve->evaluate(at).tangent;
        const double run = std::sqrt(dir.x * dir.x + dir.z * dir.z);
        if (!(run > 1e-8)) { bake.error = "the corridor needs a horizontal direction at its lip and foot"; return false; }
        const double width = sweep.widths.empty() ? profile : spline::sweep_width_at(*curve, sweep, at);
        const double dx = -dir.z * (0.5 * width / run), dz = dir.x * (0.5 * width / run);
        wa::RiverSection section{place(p.x - dx, p.y, p.z - dz), place(p.x + dx, p.y, p.z + dz)};
        section.depth = static_cast<float>(std::max(0.0, -row.section.depth)) * std::fabs(transform.m[5]);
        while (next < drops.size() && drops[next].distance < at) ++next;
        if (same && next < drops.size() && drops[next].distance == at) {
            const auto& d = drops[next++];
            const auto lip = place(d.position.x, d.surface_before, d.position.z);
            const auto toe = place(d.position.x, d.surface_after, d.position.z);
            const float x = section.right.x - section.left.x, z = section.right.z - section.left.z;
            if (d.surface_before > d.surface_after && lip.y > toe.y)
                section.toe = wa::RiverStep{lip, toe, std::sqrt(x * x + z * z), lip.y - toe.y};
        }
        sections.push_back(section);
    }
    if (sections.size() < 2) { bake.error = "the corridor and the river need a shared length"; return false; }
    return true;
}


bool river_sections(CurrentBake& bake, ecs::Entity entity, std::vector<wa::RiverSection>& sections) {
    auto& world = bake.doc->world;
    if (const auto* corridor = world.get_read<spline::SplineCorridor>(entity)) {
        const auto* sweep = world.get_read<spline::SplineSweep>(entity);
        if (!sweep) { bake.error = "the corridor needs a river sweep"; return false; }
        return authored_sections(bake, entity, *corridor, *sweep, sections);
    }
    const auto ribbon = spline::sweep_of(world, entity);
    if (!ribbon || ribbon->ring_stride < 2 || ribbon->ring_count < 2) {
        bake.error = "a river needs a sweep with two or more rings";
        return false;
    }
    const auto transform = scene::world_matrix(world, entity);
    for (std::size_t i = 0; i < ribbon->ring_count; ++i) {
        const auto* ring = &ribbon->positions[i * ribbon->ring_stride];
        sections.push_back({transform.transform_point(ring[0]), transform.transform_point(ring[ribbon->ring_stride - 1])});
    }
    return true;
}

bool solve_current(CurrentBake& bake, core::Work& work, wa::FlowField& field) {
    auto& doc = *bake.doc;
    auto& world = doc.world;
    const auto at = doc.inst.entities.find(bake.id);
    if (at == doc.inst.entities.end()) { bake.error = "the river has no instantiated entity"; return false; }
    const auto river = at->second;
    scene::TransformSystem transforms;
    (void)transforms.update(world);
    std::vector<wa::RiverSection> sections;
    if (!river_sections(bake, river, sections)) return false;
    if (bake.mouth) {
        const auto bank = [&](const auto& edge) {
            return wa::Vec3{static_cast<float>(edge.x), static_cast<float>(bake.mouth->level), static_cast<float>(edge.z)};
        };
        if (!wa::fit_mouth(sections, bank(bake.mouth->edge_left), bank(bake.mouth->edge_right), bake.error)) return false;
    }
    work.step("Read the river bed");
    wa::GroundGrid ground;
    if (bake.bed) {
        const auto& bed = *bake.bed;
        if (bed.terrain.samples < 2) { bake.error = "the river bed needs at least two terrain samples"; return false; }
        const double halo = 2 * static_cast<double>(bed.grid.cell) / static_cast<double>(bed.terrain.samples - 1);
        double bounds[4] = {1e30, 1e30, -1e30, -1e30};
        for (const auto& pair : sections) for (const auto p : {pair.left, pair.right}) {
            bounds[0] = std::min(bounds[0], static_cast<double>(p.x) - halo);
            bounds[1] = std::min(bounds[1], static_cast<double>(p.z) - halo);
            bounds[2] = std::max(bounds[2], static_cast<double>(p.x) + halo);
            bounds[3] = std::max(bounds[3], static_cast<double>(p.z) + halo);
        }
        if (!ground_region(bed.directory, bed.grid, bed.terrain, bake.root.get(), bounds, ground, bake.error)) return false;
    }
    if (work.cancelled()) return false;
    work.step("Sample the banks and rocks");
    const auto* loaded = world.get_read<wa::Water>(river);
    if (!loaded) { bake.error = "cannot read the river's Water component"; return false; }
    const auto& body = *loaded;
    wa::RiverInput input;
    input.cell = bake.cell;
    input.infer_drops = !world.has<spline::SplineCorridor>(river);
    input.fit_sheet = true;
    if (bake.mouth) {
        const auto kind = bake.mouth->kind;
        input.outlet = kind == spline::MouthKind::Sea ? wa::RiverOutlet::Sea :
                       kind == spline::MouthKind::Lake ? wa::RiverOutlet::Lake : wa::RiverOutlet::River;
        input.drift = bake.drift;
    }
    input.speed = body.flow_speed;
    input.depth = body.depth;
    physics::sync(world);
    physics::QueryFilter filter;
    filter.ignore = river;
    filter.kinematics = filter.dynamics = false;
    physics::QueryShape probe;
    probe.kind = physics::QueryShapeKind::Sphere;
    probe.size = {0.02f, 0.02f, 0.02f};
    input.wet_depth = [&](schema::Vec3 p, float bed_depth) {
        const float h = ground_depth(ground, p, bed_depth);
        if (h <= 0 || work.cancelled()) return 0.0f;
        physics::Hit hit;
        if (physics::sweep(world, probe, p, {0, -1, 0}, h, hit, filter)) return hit.distance;
        return h;
    };
    wa::RiverCurrent solution;
    if (!wa::river_current(sections, input, solution, bake.error)) return false;
    auto& result = solution.field;
    result.source = bake.stamp;
    result.drops = std::move(solution.drops);
    if (!bake.reset) for (const auto& mark : field.paint) {
        if (work.cancelled() || !wa::paint_flow(result, mark, bake.error)) return false;
    }
    field = std::move(result);
    return true;
}

void prepare_current(CurrentBake& bake, core::Work& work) {
    JAGE_PROFILE_ZONE("water.flow-bake", "water");
    wa::FlowField field;
    std::vector<std::uint8_t> previous;
    if (platform::exists(bake.full)) {
        if (!bake.assigned) { bake.error = "a file already exists at " + bake.file + ". Assign it to this river to edit it."; return; }
        if (!platform::read_file_bounded(bake.full, 18u << 20, previous)) { bake.error = "cannot read " + bake.file; return; }
        if (!bake.supplied && !wa::decode_flow_field(previous, field, bake.error)) return;
        bake.old = core::content_hash(previous);
    }
    if (bake.supplied) field = std::move(*bake.supplied);
    else if (bake.paint) {
        if (!field.source || field.source != bake.stamp) { bake.error = "bake the changed river before painting"; return; }
        if (!wa::paint_flow(field, *bake.paint, bake.error)) return;
    } else if (!solve_current(bake, work, field)) return;
    if (work.cancelled()) return;
    bake.cells = field.cells.size();
    bake.drops = field.drops.size();
    bake.strokes = field.paint.size();
    if (!wa::encode_flow_field(field, bake.bytes, bake.error)) return;
    bake.identical = previous == bake.bytes;
}


bool river_unchanged(Session& s, const CurrentBake& bake) {
    if (!s.active() || !s.project() || s.project()->resolved_root() != bake.root) return false;
    const auto* entity = s.active()->doc->find(bake.id);
    if (!entity || entity->stable != bake.stable || !component(*entity, "Water")) return false;
    wa::Water body;
    read_component(*entity, "Water", body);
    return body.flow_field.id == bake.assigned && flow_stamp(s, *s.active()->doc, bake.id) == bake.stamp;
}

CommandResult attach_current(Session& s, const CurrentBake& bake, std::size_t mark) {
    if (!river_unchanged(s, bake)) return CommandResult::fail("the river changed while writing its field");
    const auto manifest = s.assets()->manifest_snapshot();
    const auto* entry = manifest->find_path(bake.file);
    if (!entry) return CommandResult::fail("the asset scan did not find " + bake.file);
    auto value = *component(*s.active()->doc->find(bake.id), "Water");
    const auto* old = value.find("flow_field");
    if (!old || old->type() != Type::String || old->as_string() != entry->id.str()) {
        value.set("flow_field", Value(entry->id.str()));
        const auto attached = s.apply(scene::cmd_set_component(bake.id, "Water", std::move(value)));
        if (!attached.ok) return CommandResult::fail(attached.reason);
        s.join_undo(mark);
    } else if (auto* mirror = find_edit_mirror(s)) mirror->refresh_scene_files();
    return CommandResult::success(Value(Object{{"id", Value(bake.id.str())}, {"asset", Value(entry->id.str())}, {"path", Value(bake.file)},
        {"cells", whole(bake.cells)}, {"drops", whole(bake.drops)}, {"strokes", whole(bake.strokes)}, {"bytes", whole(bake.bytes.size())},
        {"changed", Value(!bake.identical)}}));
}

// Bake, replace and paint share the file transaction and assignment.
CommandResult current_edit(Session& s, const std::shared_ptr<CurrentBake>& bake) {
    if (!s.active() || !s.project() || !s.assets()) return CommandResult::fail("open a project and select a river");
    const bool paint = bake->paint.has_value();
    bake->root = s.project()->resolved_root();
    const auto& document = *s.active()->doc;
    const auto* entity = document.find(bake->id);
    wa::Water body;
    if (entity) read_component(*entity, "Water", body);
    if (body.kind != wa::WaterKind::River || !entity || !component(*entity, "Spline") || !component(*entity, "SplineSweep"))
        return CommandResult::fail("select a river with Water, Spline and SplineSweep");
    bake->stable = entity->stable;
    bake->assigned = body.flow_field.id;
    bake->stamp = flow_stamp(s, document, bake->id, bake.get());
    std::string error;
    if (!paint && !bake->supplied) {
        TerrainSubject at;
        std::string ground_error;
        if (terrain_subject(s, at, ground_error)) bake->bed = CurrentBed{at.directory, at.doc().grid(), at.doc().terrain()};
        else if (component(*entity, "SplineCorridor") && s.world_editing()) return CommandResult::fail(ground_error);
        bake->doc = std::make_shared<DocumentWorld>();
        if (!bake->doc->build(s, error)) return CommandResult::fail(error);
    }
    const auto record = s.assets()->find(s.assets()->resolve_id(assets::AssetId{body.flow_field.id}));
    if (bake->assigned && !record) return CommandResult::fail("the assigned flow field has no asset entry");
    if (paint && !record) return CommandResult::fail("bake this river before painting");
    bake->file = record ? record->path : "water/flows/" + hex16(entity->stable) + ".jageflow";
    if (!bake->file.ends_with(".jageflow") || s.assets()->package_asset(bake->file) ||
        !assets::project_file(*bake->root, bake->file, bake->full, error))
        return CommandResult::fail("expected a writable .jageflow asset below assets/ " + error);
    const auto answer = std::make_shared<std::optional<CommandResult>>();
    const std::string title = bake->supplied ? "Write River Flow" : paint ? "Paint River Flow" : "Bake River Flow";
    const auto done = [answer](Session& in, CommandResult result) {
        if (!result.ok && in.beside_frame()) in.log(core::Severity::Error, "water", result.error);
        *answer = std::move(result);
    };
    const auto work = [bake](core::Work& w) { prepare_current(*bake, w); };
    const auto commit_flow = [bake, title, done](Session& in, bool cancelled) {
        if (cancelled || !river_unchanged(in, *bake)) { done(in, CommandResult::fail("cancelled or the river changed during the bake")); return; }
        if (!bake->error.empty()) { done(in, CommandResult::fail(bake->error)); return; }
        const auto mark = in.undo_mark();
        if (bake->identical) { done(in, attach_current(in, *bake, mark)); return; }
        FilePlan plan(title);
        plan.beside = true;
        plan.write("assets/" + bake->file, std::string(reinterpret_cast<const char*>(bake->bytes.data()), bake->bytes.size()), bake->old);
        plan.with(scanned_state(in, plan));
        in.run_files(std::move(plan), std::nullopt, [bake, mark, done](Session& editor, const scene::Result& result, const FileResult&) {
            if (!result.ok) { done(editor, CommandResult::fail(result.reason)); return; }
            auto attached = attach_current(editor, *bake, mark);
            if (!attached.ok && editor.undo_mark() == mark + 1) (void)editor.undo();
            done(editor, std::move(attached));
        });
    };
    if (!s.look_beside_frame(title, work, commit_flow, error)) return CommandResult::fail(error);
    if (*answer) return std::move(**answer);
    auto pending = CommandResult::success(Value(Object{{"running", Value(title)}}));
    pending.later = [answer](Session&, CommandResult& result) {
        if (!*answer) return false;
        result = **answer;
        return true;
    };
    return pending;
}

CommandResult flow_bake(Session& s, const CommandArgs& a) {
    const auto bake = std::make_shared<CurrentBake>();
    std::string error;
    if (!finite_args(a, {"cell"}, error)) return CommandResult::fail(error);
    bake->id = id_arg(s, a);
    bake->cell = static_cast<float>(a.num("cell", 1));
    bake->reset = a.flag("reset");
    if (!(bake->cell >= 0.01f && bake->cell <= 100)) return CommandResult::fail("cell must be 0.01 to 100 metres");
    return current_edit(s, bake);
}
CommandResult flow_write(Session& s, const CommandArgs& a) {
    const auto bake = std::make_shared<CurrentBake>();
    bake->id = id_arg(s, a);
    auto& field = bake->supplied.emplace();
    double lo[2], hi[2];
    if (vector_arg(a.get("min"), lo, 2) != Got::Ok || vector_arg(a.get("max"), hi, 2) != Got::Ok)
        return CommandResult::fail("min and max each need two finite numbers [x,z]");
    field.min = {static_cast<float>(lo[0]), static_cast<float>(lo[1])};
    field.max = {static_cast<float>(hi[0]), static_cast<float>(hi[1])};
    const auto dimension = [&](const char* key, std::uint32_t& result) {
        const double n = a.num(key);
        if (!(n >= 0 && n <= 4294967295.0 && std::floor(n) == n)) return false;
        result = static_cast<std::uint32_t>(n);
        return true;
    };
    if (!dimension("width", field.width) || !dimension("height", field.height))
        return CommandResult::fail("width and height each need a whole number from 1 to 1024");
    const auto* cells = a.get("cells");
    const auto* white = a.get("white_water");
    if (!cells || cells->type() != Type::Array) return CommandResult::fail("cells needs an array of [vx,vz] or [vx,vz,turbulence]");
    if (white && white->type() != Type::Array) return CommandResult::fail("white_water needs an array of bytes");
    std::string error;
    if (!wa::detail::validate_flow_grid(field, cells->as_array().size(), white ? white->as_array().size() : 0, error)) return CommandResult::fail(error);
    field.cells.reserve(cells->as_array().size());
    for (const auto& cell : cells->as_array()) {
        double values[3]{};
        if (vector_arg(&cell, values, 2) != Got::Ok && vector_arg(&cell, values, 3) != Got::Ok)
            return CommandResult::fail("cells[" + std::to_string(field.cells.size()) + "] needs [vx,vz] or [vx,vz,turbulence] with finite numbers");
        field.cells.push_back({static_cast<float>(values[0]), static_cast<float>(values[1]), static_cast<float>(values[2])});
    }
    if (white) {
        field.white_water.reserve(white->as_array().size());
        for (const auto& byte : white->as_array()) {
            const double n = byte.is_number() ? byte.as_double() : -1;
            if (!(n >= 0 && n <= 255 && std::floor(n) == n)) {
                auto value = core::json::write_line(byte);
                value.pop_back();  // the JSON line terminator
                return CommandResult::fail("white_water[" + std::to_string(field.white_water.size()) + "] is " + value + ", expected an integer from 0 to 255");
            }
            field.white_water.push_back(static_cast<std::uint8_t>(n));
        }
    }
    return current_edit(s, bake);
}

CommandResult flow_paint(Session& s, const CommandArgs& a) {
    const auto bake = std::make_shared<CurrentBake>();
    std::string error;
    if (!finite_args(a, {"radius", "turbulence", "weight"}, error)) return CommandResult::fail(error);
    double centre[2], velocity[2];
    if (vector_arg(a.get("centre"), centre, 2) != Got::Ok || vector_arg(a.get("velocity"), velocity, 2) != Got::Ok)
        return CommandResult::fail("centre and velocity each need [x,z]");
    bake->id = id_arg(s, a);
    bake->paint = wa::FlowPaint{{static_cast<float>(centre[0]), static_cast<float>(centre[1])}, static_cast<float>(a.num("radius", 2)),
        {static_cast<float>(velocity[0]), static_cast<float>(velocity[1]), static_cast<float>(a.num("turbulence", 0))}, static_cast<float>(a.num("weight", 1))};
    return current_edit(s, bake);
}

struct BankWork {
    scene::LocalId id;
    std::string scene, name, file, error;
    std::uint64_t revision = 0;
    wa::detail::BankBody body;
    wa::detail::BankContext context;
    wa::detail::Layout layout;
    Value before, after, answer;
    bool fresh = false;
};

void prepare_bank(BankWork& job, const CommandArgs& a) {
    auto& body = job.body;
    auto& water = body.water;
    auto& layout = job.layout;
    std::string file;
    if (!job.context.root->inside(job.file,file,job.error)) return;
    job.fresh = !platform::exists(file);
    if (!wa::detail::build_bank(body,job.context,nullptr,layout,job.error)) return;
    double near[2]{}, move[3]{}, add[3]{};
    const auto at = vector_arg(a.get("at"),near,2), to = vector_arg(a.get("move"),move,3), extra = vector_arg(a.get("add"),add,3);
    const bool erase = a.flag("delete");
    if (at == Got::Bad || to == Got::Bad || extra == Got::Bad || int(erase)+int(to == Got::Ok)+int(extra == Got::Ok) > 1 ||
        (at == Got::Ok && a.get("piece"))) { job.error = "choose a piece or at [x,z], and one of move [x,y,z], delete or add [x,y,z]"; return; }
    std::uint64_t wanted = 0;
    if (a.get("piece") && !scene::parse_stable_ref(a.str("piece"),wanted)) { job.error = "piece needs a stable id"; return; }
    std::size_t count = 0;
    double best = 1e100;
    wa::BankPiece picked;
    for (const auto& pair : layout.chunks) for (const auto& p : pair.second->pieces) {
        ++count;
        const double dx = near[0]-double(p.position.x), dz = near[1]-double(p.position.z);
        const double d = dx*dx+dz*dz;
        if (p.id == wanted || (at == Got::Ok && d < best)) { picked = p; best = d; }
    }
    if ((erase || to == Got::Ok || wanted || at == Got::Ok) && !picked.id) { job.error = "no such piece on this bank"; return; }
    if (extra == Got::Ok) {
        if (at == Got::Ok || wanted) { job.error = "an addition needs only its position and band"; return; }
        std::uint64_t band = 0;
        if (!a.whole("band",0,0,layout.rule.bands.size()-1,band,job.error)) return;
        const auto& b = layout.rule.bands[static_cast<std::size_t>(band)];
        if (b.prefabs.empty()) { job.error = "choose a band that holds prefabs"; return; }
        picked.band = static_cast<std::uint32_t>(band);
        picked.scale = (b.small+b.large)*0.5f;
        picked.id = core::xxh64(add,sizeof add,body.id) | scene::kFirstStableRef;
        while (layout.edits.contains(picked.id)) picked.id = core::hash_combine(picked.id,1) | scene::kFirstStableRef;
        ++count;
    }
    if (erase || to == Got::Ok || extra == Got::Ok) {
        const auto* xyz = extra == Got::Ok ? add : move;
        if (erase) --count;
        else {
            for (int i = 0; i < 3; ++i) if (std::abs(xyz[i]) > 1e8) { job.error = "position outside the bank grid"; return; }
            picked.position = {float(xyz[0]),float(xyz[1]),float(xyz[2])};
        }
        const auto* name = wa::detail::piece_model(layout,picked);
        if (!name) { job.error = "cannot find the model of that piece"; return; }
        if (picked.band == 64) picked.band = layout.edits.at(picked.id).piece.band;
        layout.edits[picked.id] = wa::BankEdit{picked,erase,*name};
        water.bank_edits = schema::intern(wa::write_bank_edits(layout.edits));
    }
    job.after = job.before;
    job.after.set("bank_rule",job.name);
    job.after.set("bank_seed",whole(water.bank_seed));
    if (water.bank_edits != schema::StringId{}) job.after.set("bank_edits",Value(schema::intern_text(water.bank_edits)));
    Object out{{"id",job.id.str()},{"rule",job.name},{"pieces",whole(count)},{"chunks",whole(layout.chunks.size())},{"seed",whole(water.bank_seed)}};
    out.emplace_back("pieces_per_10m",layout.metres > 0 ? double(count)*10/layout.metres : 0);
    if (picked.id) {
        out.emplace_back("piece",hex16(picked.id));
        out.emplace_back("position",vec(picked.position));
        out.emplace_back("band",whole(picked.band));
    }
    job.answer = Value(std::move(out));
}

CommandResult bank_command(Session& s, const CommandArgs& a) {
    if (!s.active() || !s.project() || s.playing()) return CommandResult::fail("select Water in an open scene outside Play");
    auto job = std::make_shared<BankWork>();
    job->id = id_arg(s,a);
    const auto& doc = *s.active()->doc;
    if (!wa::detail::bank_body(doc,job->id,job->body)) return CommandResult::fail("select a lake or a river with Spline and SplineSweep");
    auto& water = job->body.water;
    job->before = *component(*doc.find(job->id),"Water");
    job->name = a.str("rule",schema::intern_text(water.bank_rule));
    if (job->name.empty() && a.get("rule")) {
        auto after = job->before;
        after.set("bank_rule",Value(""));
        auto r = s.apply(scene::cmd_set_component(job->id,"Water",std::move(after)));
        return r.ok ? CommandResult::success() : CommandResult::fail(r.reason);
    }
    if (!wa::bank_name(job->name)) return CommandResult::fail("choose a bank rule by name without its folder or extension");
    std::uint64_t seed = 0;
    std::string error;
    if (!a.whole("seed",water.bank_seed,0,UINT32_MAX,seed,error)) return CommandResult::fail(error);
    water.bank_seed = static_cast<std::uint32_t>(seed);
    water.bank_rule = schema::intern(job->name);
    job->file = "assets/water/banks/" + job->name + ".bank.json";
    job->scene = s.active()->name;
    job->revision = s.active()->revision;
    job->context.root = s.project()->resolved_root();
    job->context.cache = s.project()->cache_root();
    job->context.grid = doc.grid();
    job->context.terrain = doc.terrain();
    if (const auto* entry = s.project()->document(job->scene)) job->context.directory = entry->path;
    auto answer = std::make_shared<std::optional<CommandResult>>();
    const auto done = [answer](Session& in, CommandResult result) {
        if (!result.ok && in.beside_frame()) in.log(core::Severity::Error,"water",result.error);
        *answer = std::move(result);
    };
    const auto commit = [job,done](Session& in, bool cancelled) {
        if (cancelled || !in.active() || in.active()->name != job->scene || in.active()->revision != job->revision) {
            done(in,CommandResult::fail("cancelled or the water changed")); return;
        }
        if (!job->error.empty()) { done(in,CommandResult::fail(job->error)); return; }
        const auto complete = [job,done](Session& editor, const scene::Result& result) {
            if (!result.ok) { done(editor,CommandResult::fail(result.reason)); return; }
            if (auto* mirror = find_edit_mirror(editor)) mirror->refresh_scene_files();
            const auto per = core::saturate_cast<long long>(std::round(job->answer.find("pieces_per_10m")->as_double()));
            editor.log(core::Severity::Info,"water",job->name + " laid about " + std::to_string(per) + " pieces per 10 m of bank");
            done(editor,CommandResult::success(job->answer));
        };
        const auto command = scene::cmd_set_component(job->id,"Water",job->after);
        if (!job->fresh) {
            if (core::json::write_line(job->before) == core::json::write_line(job->after)) {
                if (auto* mirror = find_edit_mirror(in)) mirror->refresh_scene_files();
                done(in,CommandResult::success(job->answer));
            } else complete(in,in.apply(command));
            return;
        }
        FilePlan plan("Lay Bank");
        plan.beside = true;
        plan.write(job->file,job->layout.text);
        plan.with(scanned_state(in,plan));
        in.run_files(std::move(plan),command,[complete](Session& editor,const scene::Result& r,const FileResult&) { complete(editor,r); });
    };
    if (!s.look_beside_frame("Lay Bank",[job,a](core::Work&) { prepare_bank(*job,a); },commit,error)) return CommandResult::fail(error);
    if (*answer) return std::move(**answer);
    auto pending = CommandResult::success(Value(Object{{"running","Lay Bank"}}));
    pending.later = [answer](Session&,CommandResult& result) {
        if (!*answer) return false;
        result = **answer;
        return true;
    };
    return pending;
}
constexpr CommandParam kBank[] = {
    {"id","string","The Water object, default the selection."}, {"rule","string","A name in assets/water/banks, empty to clear. Without rule, lay the assigned bank."},
    {"seed","number","Unsigned 32-bit pattern seed."}, {"at","array","Find the nearest piece to [x,z] in metres."}, {"piece","string","A stable piece id instead of at."},
    {"move","array","Keep this piece at [x,y,z] in metres."}, {"delete","bool","Keep this place empty."},
    {"add","array","Add a piece kept at [x,y,z] in metres."}, {"band","number","Band of the addition, counting from zero."}
};
template<int I> bool bank_action(Session&, std::string_view entity, const Value& value, Value& out) {
    out = Value(Object{{"id",Value(entity)}});
    if constexpr (I < 4) {
        constexpr const char* names[] = {"mountain-stream","meadow-river","lake-shore","built-quay"};
        out.set("rule",Value(names[I]));
    } else if (!value.find("bank_rule") || value.find("bank_rule")->as_string().empty()) return false;
    return true;
}

bool flow_action(Session& s, std::string_view entity, const Value&, Value& out, bool stale) {
    const auto id = scene::LocalId::parse(entity);
    const auto* row = s.active() ? s.active()->doc->find(id) : nullptr;
    wa::Water water;
    if (row) read_component(*row, "Water", water);
    if (!row || water.kind != wa::WaterKind::River) return false;
    bool changed = false;
    if (auto* mirror = find_edit_mirror(s); mirror && mirror->world()) {
        const auto field = wa::flow_field(*mirror->world(), mirror->entity(id));
        if (field && field->field.source) changed = field->field.source != flow_stamp(s, *s.active()->doc, id);
    }
    if (changed != stale) return false;
    out = Value(Object{{"id", Value(std::string(entity))}});
    return true;
}

bool bake_action(Session& s, std::string_view id, const Value& v, Value& out) { return flow_action(s, id, v, out, false); }
bool stale_action(Session& s, std::string_view id, const Value& v, Value& out) { return flow_action(s, id, v, out, true); }

constexpr CommandParam kFlowBake[] = {
    {"id", "string", "The river entity. Defaults to the selection."}, {"cell", "number", "Grid spacing in metres, 0.01 to 100. Defaults to 1."},
    {"reset", "bool", "Discard painted adjustments."}};
constexpr CommandParam kFlowWrite[] = {
    {"id", "string", "The river entity. Defaults to the selection."},
    {"min", "array", "Minimum [x,z] in world metres.", true}, {"max", "array", "Maximum [x,z] in world metres.", true},
    {"width", "number", "Cells along X, 1 to 1024.", true}, {"height", "number", "Cells along Z, 1 to 1024.", true},
    {"cells", "array", "Rows from minimum Z, X first. Each cell is [vx,vz] or [vx,vz,turbulence].", true},
    {"white_water", "array", "Optional white water, one integer from 0 to 255 per cell."}};
constexpr CommandParam kFlowPaint[] = {
    {"id", "string", "The river entity. Defaults to the selection."}, {"centre", "array", "Brush centre [x,z] in world metres.", true},
    {"radius", "number", "Radius in metres. Defaults to 2."}, {"velocity", "array", "Velocity [x,z] in m/s.", true},
    {"turbulence", "number", "Turbulence from 0 to 1."}, {"weight", "number", "Brush strength up to 1."}};

// The active document's world: the editor's own mirror, or one made for the question.
struct Asked {
    BakeWorld bake;
    EditMirror* mirror = nullptr;
    bool open(Session& s) {
        std::string error;
        mirror = s.beside_frame() ? &edit_mirror(s) : find_edit_mirror(s);
        if (mirror) return mirror->sync(error) && mirror->world() != nullptr;
        if (!bake.build(s)) return false;
        if (auto bind = scene::prepare_scene_files(*s.project(), bake.doc, true)) bind(bake.world, bake.inst.order);
        return true;
    }
    ecs::World& world() { return mirror ? *mirror->world() : bake.world; }
    scene::LocalId owner(std::uint64_t id) const {
        if (mirror) return mirror->owner_of(id);
        const auto it = bake.local_of.find(id);
        return it == bake.local_of.end() ? scene::LocalId{} : it->second;
    }
};

// ---- water.fall.set and water.fall.info (manual 37, "Waterfalls") ----------------------------------------------------------------

struct FallSwitch { const char* name; bool wa::WaterFall::*field; };
struct FallGain { const char* name; float wa::WaterFall::*field; };
constexpr FallSwitch kFallSwitches[] = {{"falls", &wa::WaterFall::falls}, {"sound", &wa::WaterFall::sound}};
constexpr FallGain kFallGains[] = {{"foam", &wa::WaterFall::foam}, {"spray", &wa::WaterFall::spray}, {"mist", &wa::WaterFall::mist}, {"wet", &wa::WaterFall::wet}};

CommandResult fall_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!finite_args(a, {"foam", "spray", "mist", "wet"}, error)) return CommandResult::fail(error);
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    wa::Water w;
    if (component(*e, "Water") != nullptr) read_component(*e, "Water", w);
    if (component(*e, "Water") == nullptr || w.kind != wa::WaterKind::River) return CommandResult::fail("entity " + id.str() + " is no river: run water.add with kind River first");
    wa::WaterFall f;
    read_component(*e, "WaterFall", f);
    Object now;
    for (const FallSwitch& k : kFallSwitches) {
        if (const Value* v = a.get(k.name); v != nullptr && !v->is_null()) {
            if (v->type() != Type::Bool) return CommandResult::fail(std::string(k.name) + " is true or false");
            f.*k.field = v->as_bool();
        }
        now.emplace_back(k.name, Value(f.*k.field));
    }
    for (const FallGain& k : kFallGains) {
        if (a.get(k.name) != nullptr) f.*k.field = fnum(a, k.name, f.*k.field, 0, 4);
        now.emplace_back(k.name, Value(static_cast<double>(f.*k.field)));
    }
    std::vector<scene::Command> batch;
    batch.push_back(scene::cmd_set_component(id, "WaterFall", component_value("WaterFall", f)));
    return commit(s, id, std::move(batch), std::move(now));
}

CommandResult fall_info(Session& s, const CommandArgs& a) {
    constexpr std::string_view kPools[] = {"none", "river", "lake", "sea"};
    const scene::LocalId only = a.str("id").empty() ? scene::LocalId{} : id_arg(s, a);
    Asked asked;
    if (!asked.open(s)) return CommandResult::fail("no active scene");
    std::vector<ecs::Entity> rivers;
    ecs::Query water(asked.world(), ecs::QueryDesc{{ecs::type_id<wa::Water>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : water.chunks()) {
        const auto w = v.get_read<wa::Water>();
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && w[r].kind == wa::WaterKind::River) rivers.push_back(v.entities()[r]);
    }
    std::sort(rivers.begin(), rivers.end(), [](ecs::Entity x, ecs::Entity y) { return x.id() < y.id(); });
    const auto far = [](core::Vec3d p) { return Value(Array{Value(p.x), Value(p.y), Value(p.z)}); };
    Array falls;
    for (const ecs::Entity e : rivers) {
        const scene::LocalId river = asked.owner(e.id());
        if (only.valid() && !(river == only)) continue;
        const std::shared_ptr<const wa::RiverFalls> of = wa::falls_of(asked.world(), e);
        if (of == nullptr) continue;
        for (const wa::Fall& f : of->falls)
            falls.emplace_back(Value(Object{{"river", Value(river.valid() ? river.str() : std::string())}, {"lip", Value(f.lip)}, {"foot", Value(f.foot)}, {"edge", far(f.edge)}, {"landing", far(f.landing)},
                                            {"height", Value(f.height)}, {"width", Value(f.width)}, {"width_foot", Value(f.width_foot)}, {"seconds", Value(f.seconds)}, {"launch", Value(f.launch)}, {"impact", Value(f.impact)},
                                            {"discharge", Value(f.discharge)}, {"strands", Value(f.strands)}, {"power", Value(f.power)}, {"pool", Value(std::string(kPools[static_cast<std::size_t>(f.pool)]))},
                                            {"foam", Value(f.foam)}, {"spray", Value(f.spray)}, {"mist", Value(f.mist)}, {"wet", Value(f.wet)}}));
    }
    return CommandResult::success(Value(Object{{"falls", Value(std::move(falls))}}));
}

CommandResult water_sample(Session& s, const CommandArgs& a) {
    double p[3];
    if (vector_arg(a.get("position"), p, 3) != Got::Ok) return CommandResult::fail("position: [x, y, z]");
    std::string error;
    if (!finite_args(a, {"seconds", "hz"}, error)) return CommandResult::fail(error);
    const auto hz = static_cast<std::uint32_t>(std::clamp(a.num("hz", 30), 1.0, 1000.0));
    const auto step = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(std::clamp(a.num("seconds", 0), 0.0, 1e7) * hz)));
    Asked asked;
    if (!asked.open(s)) return CommandResult::fail("no active scene");
    ecs::World& world = asked.world();
    const auto owner = [&](std::uint64_t id) { return asked.owner(id); };
    wa::SurfaceSample out;
    const schema::Vec3 point{static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
    const bool found = wa::sample_water(world, point, step, hz, out);
    std::string excluder;
    if (const auto dry = wa::dry_volumes(world); dry != nullptr) {
        const auto ocean = wa::ocean_at(world, step, hz, false);
        if (const auto by = owner(dry->volume_at(point, ocean.present ? ocean.level : point.y, {}, !ocean.present).id()); by.valid()) excluder = by.str();
    }
    if (!found) {
        Object none{{"water", Value(false)}};
        if (!excluder.empty()) none.emplace_back("excluder", Value(excluder));
        return CommandResult::success(Value(std::move(none)));
    }
    const auto surface = owner(out.surface.id());
    return CommandResult::success(Value(Object{{"water", Value(true)}, {"surface", Value(surface.valid() ? surface.str() : std::string())}, {"height", Value(static_cast<double>(out.height))},
                                               {"depth", Value(static_cast<double>(out.height) - p[1])}, {"normal", vec(out.normal)}, {"velocity", vec(out.velocity)}, {"step", whole(step)}, {"excluder", Value(excluder)}}));
}

constexpr CommandParam kRegionAdd[] = {
    {"name", "string", "The new region's name."},
    {"position", "array", "Origin [x,y,z] in metres."}, {"points", "array", "Polygon of local [x,z] pairs in winding order."},
    {"blend", "number", "Width in metres centred on an edge."}, {"priority", "number", "Higher integers win."},
    {"min_y", "number", "Bottom in metres relative to the origin."}, {"max_y", "number", "Top in metres, equal heights remove the limits."},
    {"time_of_day", "number", "Local hour at step zero."}, {"sun_azimuth", "number", "Sun arc rotation in degrees."},
    {"sun_peak_elevation", "number", "Noon altitude in degrees."}, {"turbidity", "number", "Aerosol density."},
    {"rayleigh", "number", "Air scattering."}, {"ozone", "number", "Ozone absorption."}, {"aerosol_tint", "array", "Linear RGBA haze tint."},
    {"cloud_coverage", "number", "Fraction covered."}, {"cloud_density", "number", "Cloud density."},
    {"fog_density", "number", "Haze extinction per metre."}, {"fog_layer_density", "number", "Low fog extinction per metre."},
    {"fog_layer_height", "number", "Low fog scale height in metres."}, {"sun_light_scale", "number", "Direct sun multiplier."},
    {"fog_layer_at_viewer", "bool", "Measure low fog at the viewer's height."},
    {"sun_tint", "array", "Linear RGBA sun tint."}, {"ambient_scale", "number", "Ambient intensity multiplier."},
    {"shadow_scale", "number", "Shadow strength multiplier."}, {"exposure", "number", "Additional post exposure in stops."},
    {"profile", "string", "Volume profile asset id in hex, empty to clear."},
    {"entity", "string", "The new region's local id, which a replay passes."}, {"stable", "string", "The new region's stable id, which a replay passes."}
};

constexpr auto kRegionSet = [] {
    std::array<CommandParam, std::size(kRegionAdd) - 2> params;
    std::copy_n(kRegionAdd, params.size(), params.begin());
    params[0] = {"id", "string", "Entity to edit, default the selection."};
    return params;
}();

CommandResult edit_region(Session& s, const CommandArgs& a, bool create) {
    auto& d = *s.active()->doc;
    Target t;
    t.created = create;
    t.id = create ? (a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"))) : id_arg(s, a);
    const auto* e = d.find(t.id);
    std::vector<scene::Command> batch;
    scene::Transform transform;
    spline::Spline shape;
    shape.points = {{-10, 0, -10}, {10, 0, -10}, {10, 0, 10}, {-10, 0, 10}};
    wt::EnvironmentRegion look;
    if (create) {
        if (!t.id.valid() || e) return CommandResult::fail("A free region entity id is required.");
        t.stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
        auto cmd = scene::cmd_create(a.str("name", "Environment Region"), {}, 0xFFFFFFFFu, t.id);
        cmd.stable = t.stable;
        batch.push_back(cmd);
    } else {
        if (!e || !component(*e, "EnvironmentRegion") || !component(*e, "Spline")) return CommandResult::fail("Select an environment region.");
        read_component(*e, "EnvironmentRegion", look);
        read_component(*e, "Spline", shape);
        read_component(*e, "Transform", transform);
    }
    double position[3];
    if (a.get("position")) {
        if (vector_arg(a.get("position"), position, 3) != Got::Ok) return CommandResult::fail("Expected position [x,y,z].");
        for (double v : position) if (std::abs(v) > 1e7) return CommandResult::fail("Position exceeds ten million metres.");
        transform.position = {static_cast<float>(position[0]), static_cast<float>(position[1]), static_cast<float>(position[2])};
    }
    if (const Value* points = a.get("points")) {
        if (points->type() != Type::Array || points->as_array().size() > 4096) return CommandResult::fail("Expected 3 to 4096 polygon vertices.");
        shape.points.clear();
        for (const auto& pair : points->as_array()) {
            double xz[2];
            if (vector_arg(&pair, xz, 2) != Got::Ok || std::abs(xz[0]) > 1e7 || std::abs(xz[1]) > 1e7)
                return CommandResult::fail("Expected local [x,z] pairs within ten million metres.");
            shape.points.push_back({static_cast<float>(xz[0]), 0, static_cast<float>(xz[1])});
        }
    }
    if (!wt::valid_polygon({shape.points.data(), shape.points.size()})) return CommandResult::fail("A region needs three or more distinct vertices enclosing area.");
    shape.closed = true;
    shape.tension = 0;
    Value values = component_value("EnvironmentRegion", look);
    const auto& type = *schema::find_type("EnvironmentRegion");
    for (const auto& field : type.fields) {
        const auto* v = a.get(field.name);
        if (!v) continue;
        if (field.name == "profile" && (v->type() != Type::String || (!v->as_string().empty() &&
            (v->as_string().size() != 16 || v->as_string().find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))))
            return CommandResult::fail("Expected a 16-digit hex volume profile id or an empty string.");
        if (field.name == "priority" && (!v->is_number() || std::trunc(v->as_double()) != v->as_double()))
            return CommandResult::fail("Expected an integer priority.");
        if (field.kind == schema::Kind::Color) {
            double rgba[4];
            if (vector_arg(v, rgba, 4) != Got::Ok) return CommandResult::fail("Expected a linear RGBA tint.");
            for (double c : rgba) if (c < 0 || c > 1) return CommandResult::fail("Tint channels must be in [0,1].");
        }
        values.set(field.name, *v);
    }
    std::vector<schema::Issue> issues;
    if (!schema::from_json(type, values, &look, issues, scene::scene_ref_codec()))
        return CommandResult::fail(issues.front().field + " " + issues.front().message);
    if (look.min_y > look.max_y) return CommandResult::fail("min_y exceeds max_y.");
    if (create || a.get("position")) batch.push_back(scene::cmd_set_component(t.id, "Transform", component_value("Transform", transform)));
    batch.push_back(scene::cmd_set_component(t.id, "Spline", component_value("Spline", shape)));
    batch.push_back(scene::cmd_set_component(t.id, "EnvironmentRegion", component_value("EnvironmentRegion", look)));
    auto result = commit(s, t.id, std::move(batch), {{"points", whole(shape.points.size())}, {"settings", std::move(values)}});
    record_ids(result, a, t);
    if (result.ok && create) select_made(s, result, t.id);
    return result;
}

CommandResult region_add(Session& s, const CommandArgs& a) { return edit_region(s, a, true); }
CommandResult region_set(Session& s, const CommandArgs& a) { return edit_region(s, a, false); }

CommandResult region_sample(Session& s, const CommandArgs& a) {
    double p[3];
    if (vector_arg(a.get("position"), p, 3) != Got::Ok) return CommandResult::fail("Expected position [x,y,z].");
    std::string error;
    if (!finite_args(a, {"seconds", "hz"}, error)) return CommandResult::fail(error);
    const auto hz = static_cast<std::uint32_t>(std::clamp(a.num("hz", 30), 1.0, 1000.0));
    const auto step = jage::core::saturate_cast<std::uint64_t>(std::round(std::clamp(a.num("seconds", 0), 0.0, 1e7) * hz));
    BakeWorld bake;
    if (!bake.build(s)) return CommandResult::fail("No active scene.");
    const wt::Vec3 at{static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
    const auto regions = wt::regions_at(bake.world, at);
    const auto* base = wt::find_sky(bake.world);
    auto sky = base ? *base : wt::Sky{};
    regions.apply(sky);
    const auto weather = wt::resolve(bake.world, step, hz, at);
    Array layers;
    for (const auto& layer : regions.layers) {
        if (layer.weight <= 0) continue;
        layers.emplace_back(Object{{"id", Value(bake.local_of[layer.entity.id()].str())}, {"weight", Value(layer.weight)},
                                    {"profile", Value(hex16(layer.look.profile.id))}});
    }
    return CommandResult::success(Value(Object{{"coverage", Value(regions.coverage)}, {"regions", Value(std::move(layers))},
        {"time_of_day", Value(wt::hours_at(sky, step, hz))}, {"turbidity", Value(static_cast<double>(sky.turbidity))},
        {"fog_density", Value(static_cast<double>(weather.fog_density))}, {"cloud_coverage", Value(static_cast<double>(weather.cloud_coverage))},
        {"fog_layer_density", Value(static_cast<double>(weather.fog_layer_density))}, {"fog_layer_height", Value(static_cast<double>(weather.fog_layer_height))},
        {"sun_light_scale", Value(static_cast<double>(weather.sun_light_scale))}, {"ambient_scale", Value(static_cast<double>(regions.ambient_scale))},
        {"exposure", Value(static_cast<double>(regions.exposure))}}));
}

// the clouds over a point, whether the land reaches them and the rain that falls there; without a frame loop the terrain the view did not load is read here
Value clouds_over(Session& s, ecs::World& world, std::uint64_t step, std::uint32_t hz, const wt::Vec3& at, double x, double z, float& rain) {
    const ecs::World* shown = scene_view(s).shown_world();
    std::shared_ptr<const wt::CloudGround> land = shown != nullptr ? wt::cloud_ground(*shown) : nullptr;
    const scene::Document& d = *s.active()->doc;
    std::string error;
    if (land == nullptr && !s.frame_loop && s.project() != nullptr && d.kind() == scene::DocumentKind::World) land = streaming::project_cloud_ground(*s.project(), s.active()->name, error);
    wt::set_cloud_ground(world, land);
    rain = wt::resolve(world, step, hz, at).rain;
    const wt::CloudMoment moment = wt::cloud_moment(world, step, hz);
    const wt::CloudOver first = wt::cloud_over(moment.sky(), x, z), second = moment.weather.second_coverage > 0 ? wt::cloud_over(moment.sky(), x, z, 1) : wt::CloudOver{};
    const wt::CloudOver& over = first.cloud || !second.cloud ? first : second;
    const wt::CloudLandReport report = wt::cloud_land_report(moment.sky());
    const auto number = [](float v) { return Value(static_cast<double>(v)); };
    Object out{{"over", Value(over.cloud)}, {"base", number(over.base)}, {"top", number(over.top)}, {"coverage", number(over.coverage)}, {"gap", number(over.gap)}, {"standing", number(over.stands)}};
    if (report.land) {
        out.emplace_back("highest_ground", number(report.highest));
        out.emplace_back("reaches_ground", Value(report.reaches()));
    }
    out.emplace_back("land", Value(!error.empty() ? error : wt::cloud_land_line(report)));
    wt::set_cloud_ground(world, nullptr);
    return Value(std::move(out));
}

CommandResult weather_sample(Session& s, const CommandArgs& a) {
    double p[3];
    if (vector_arg(a.get("position"), p, 3) != Got::Ok) return CommandResult::fail("position: [x, y, z]");
    std::string error;
    if (!finite_args(a, {"seconds", "hz"}, error)) return CommandResult::fail(error);
    const auto hz = static_cast<std::uint32_t>(std::clamp(a.num("hz", 30), 1.0, 1000.0));
    const auto step = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(std::clamp(a.num("seconds", 0), 0.0, 1e7) * hz)));
    BakeWorld bake;
    if (!bake.build(s)) return CommandResult::fail("no active scene");
    const wt::Vec3 at{static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
    const wt::ResolvedWeather r = wt::resolve(bake.world, step, hz, at);
    if (!r.present) return CommandResult::success(Value(Object{{"weather", Value(false)}}));
    // the wind there and then with the gust front over the point
    const wt::WindSample wind = wt::wind_sample(bake.world, step, hz, at);
    // the zones over the point with their weights, in blending order
    Array zones;
    const jage::schema::Vec3d over = wt::zone_position(bake.world, at);
    for (const wt::ResolvedZone& z : wt::zones_at(bake.world, step, hz, false)) {
        const double weight = wt::zone_weight(z, over.x, over.y, over.z);
        if (weight <= 0) continue;
        const auto it = bake.local_of.find(z.entity.id());
        zones.push_back(Value(Object{{"id", Value(it != bake.local_of.end() ? it->second.str() : std::string())}, {"weight", Value(weight)}}));
    }
    float rain = 0;
    Value clouds = clouds_over(s, bake.world, step, hz, at, over.x, over.z, rain);
    return CommandResult::success(Value(Object{{"weather", Value(true)}, {"wind_speed", Value(static_cast<double>(r.wind_speed))}, {"wind_direction", Value(static_cast<double>(r.wind_direction))},
                                               {"gustiness", Value(static_cast<double>(r.gustiness))}, {"cloud_coverage", Value(static_cast<double>(r.cloud_coverage))}, {"cloud_density", Value(static_cast<double>(r.cloud_density))},
                                               {"cloud_type", Value(static_cast<double>(r.cloud_type))}, {"cloud_altitude", Value(static_cast<double>(r.cloud_altitude))}, {"cloud_thickness", Value(static_cast<double>(r.cloud_thickness))},
                                               {"cloud_terrain", Value(static_cast<double>(r.cloud_terrain))}, {"cloud_peaks", Value(static_cast<double>(r.cloud_peaks))}, {"second_coverage", Value(static_cast<double>(r.second_coverage))},
                                               {"rain", Value(static_cast<double>(rain))}, {"fog_density", Value(static_cast<double>(r.fog_density))}, {"cirrus", Value(static_cast<double>(r.cirrus))},
                                               {"fog_layer_density", Value(static_cast<double>(r.fog_layer_density))}, {"fog_layer_height", Value(static_cast<double>(r.fog_layer_height))},
                                               {"fog_layer_albedo", Value(static_cast<double>(r.fog_layer_albedo))}, {"sun_light_scale", Value(static_cast<double>(r.sun_light_scale))},
                                               {"mist", Value(static_cast<double>(r.mist))}, {"mist_patches", Value(static_cast<double>(r.mist_patches))}, {"mist_patch_size", Value(static_cast<double>(r.mist_patch_size))},
                                               {"lighting", Value(static_cast<double>(r.lighting))},
                                               {"wind", Value(Array{Value(static_cast<double>(wind.velocity.x)), Value(static_cast<double>(wind.velocity.y)), Value(static_cast<double>(wind.velocity.z))})},
                                               {"gust", Value(static_cast<double>(wind.share))}, {"exposure", Value(static_cast<double>(wind.exposure))},
                                               {"clouds", std::move(clouds)}, {"zones", Value(std::move(zones))}, {"step", whole(step)}}));
}

CommandResult water_info(Session& s, const CommandArgs&) {
    const scene::Document& d = *s.active()->doc;
    std::int64_t lakes = 0, rivers = 0, buoyant = 0, points = 0, zones = 0, dry = 0;
    Object out;
    for (const scene::LocalId id : d.all()) {
        const scene::Entity& e = *d.find(id);
        if (const Value* w = component(e, "Water")) {
            const Value* k = w->find("kind");
            ++(k != nullptr && k->type() == Type::String && k->as_string() == "River" ? rivers : lakes);
        }
        if (component(e, "WeatherZone") != nullptr) ++zones;
        if (component(e, "WaterExcluder") != nullptr) ++dry;
        if (const Value* b = component(e, "Buoyant")) {
            ++buoyant;
            if (const Value* pts = b->find("points"); pts != nullptr && pts->type() == Type::Array) points += static_cast<std::int64_t>(pts->as_array().size());
        }
    }
    if (const scene::LocalId oid = first_with(d, "Ocean"); oid.valid()) {
        wa::Ocean o;
        scene::Transform tr;
        read_component(*d.find(oid), "Ocean", o);
        read_component(*d.find(oid), "Transform", tr);
        const wa::Sampler sampler(wa::sea_state(o));
        out.emplace_back("ocean", Value(Object{{"id", Value(oid.str())}, {"preset", Value(std::string(kOceanPresets[static_cast<std::size_t>(o.preset)]))}, {"level", Value(static_cast<double>(tr.position.y))},
                                               {"significant_wave_height", Value(static_cast<double>(sampler.significant_wave_height()))}, {"modes", whole(sampler.mode_count())},
                                               {"tier", Value(std::string(kTiers[static_cast<std::size_t>(o.tier)]))}}));
    }
    if (const scene::LocalId wid = first_with(d, "Weather"); wid.valid()) {
        wt::Weather w;
        read_component(*d.find(wid), "Weather", w);
        const auto num = [](float v) { return Value(static_cast<double>(v)); };
        out.emplace_back("weather", Value(Object{{"id", Value(wid.str())}, {"preset", Value(std::string(kWeathers[static_cast<std::size_t>(w.preset)]))}, {"target", Value(std::string(kWeathers[static_cast<std::size_t>(w.target)]))},
                                                 {"tier", Value(std::string(kTiers[static_cast<std::size_t>(w.tier)]))}, {"sun_shadow", Value(std::string(kSunShadows[static_cast<std::size_t>(w.sun_shadow)]))},
                                                 {"cloud_shading", Value(std::string(kCloudShadings[static_cast<std::size_t>(w.cloud_shading)]))}, {"cloud_form", Value(std::string(kCloudForms[static_cast<std::size_t>(w.cloud_form)]))},
                                                 {"rain_source", Value(std::string(kRainSources[static_cast<std::size_t>(w.rain_source)]))}, {"fog_source", Value(std::string(kFogSources[static_cast<std::size_t>(w.fog_source)]))},
                                                 {"cloud_light", Value(static_cast<double>(w.cloud_light))},
                                                 {"gust_size", Value(static_cast<double>(w.gust_size))}, {"gust_shelter", Value(static_cast<double>(w.gust_shelter))},
                                                 {"sun_light_scale", Value(static_cast<double>(w.sun_light_scale))}, {"mist", Value(static_cast<double>(w.mist))},
                                                 {"cloud_altitude", num(w.cloud_altitude)}, {"cloud_altitude_above", Value(std::string(kCloudHeights[static_cast<std::size_t>(w.cloud_altitude_above)]))},
                                                 {"target_altitude", num(w.target_altitude)}, {"cloud_thickness", num(w.cloud_thickness)}, {"cloud_day_rise", num(w.cloud_day_rise)},
                                                 {"cloud_spread", num(w.cloud_spread)}, {"cloud_terrain", num(w.cloud_terrain)}, {"cloud_peaks", num(w.cloud_peaks)},
                                                 {"second_coverage", num(w.second_coverage)}, {"second_density", num(w.second_density)}, {"second_altitude", num(w.second_altitude)},
                                                 {"second_thickness", num(w.second_thickness)}, {"second_type", num(w.second_type)}}));
    }
    if (const scene::LocalId nid = first_with(d, "Snow"); nid.valid()) {
        wt::Snow snow;
        read_component(*d.find(nid), "Snow", snow);
        Object lying = snow_values(snow);
        lying.emplace(lying.begin(), "id", Value(nid.str()));
        out.emplace_back("snow", Value(std::move(lying)));
    }
    if (const scene::LocalId wid = world_wetness(d); wid.valid()) {
        wt::Wetness wet;
        read_component(*d.find(wid), "Wetness", wet);
        Object lies = wetness_values(wet);
        lies.emplace(lies.begin(), "id", Value(wid.str()));
        out.emplace_back("wetness", Value(std::move(lies)));
    }
    if (const scene::LocalId sid = first_with(d, "Sky"); sid.valid()) {
        wt::Sky sky;
        read_component(*d.find(sid), "Sky", sky);
        out.emplace_back("sky", Value(Object{{"id", Value(sid.str())}, {"time_of_day", Value(static_cast<double>(sky.time_of_day))}, {"day_length_minutes", Value(static_cast<double>(sky.day_length_minutes))},
                                             {"sun_by_location", Value(sky.sun_by_location)}, {"latitude", Value(static_cast<double>(sky.latitude))},
                                             {"day_of_year", Value(static_cast<std::int64_t>(sky.day_of_year))}, {"north_degrees", Value(static_cast<double>(sky.north_degrees))},
                                             {"mirror_east", Value(sky.mirror_east)}, {"aerosol_height", Value(static_cast<double>(sky.aerosol_height))}, {"aerosol_anisotropy", Value(static_cast<double>(sky.aerosol_anisotropy))},
                                             {"aerosol_albedo", Value(static_cast<double>(sky.aerosol_albedo))}, {"moon_phase", Value(static_cast<double>(sky.moon_phase))},
                                             {"night_sky", Value(sky.night_sky)}, {"airglow", Value(static_cast<double>(sky.airglow))}, {"milky_way", Value(static_cast<double>(sky.milky_way))},
                                             {"moon_angular_diameter", Value(static_cast<double>(sky.moon_angular_diameter))}, {"moon_disc", Value(static_cast<double>(sky.moon_disc))},
                                             {"moon_disc_white", Value(static_cast<double>(sky.moon_disc_white))}, {"moon_sky", Value(static_cast<double>(sky.moon_sky))},
                                             {"moon_face", Value(sky.moon_face.id != 0 ? assets::AssetId{sky.moon_face.id}.str() : std::string())},
                                             {"aerosol_tint", Value(Array{Value(static_cast<double>(sky.aerosol_tint.r)), Value(static_cast<double>(sky.aerosol_tint.g)), Value(static_cast<double>(sky.aerosol_tint.b))})}}));
    }
    out.emplace_back("lakes", Value(lakes));
    out.emplace_back("rivers", Value(rivers));
    out.emplace_back("excluders", Value(dry));
    out.emplace_back("buoyant", Value(buoyant));
    out.emplace_back("buoyancy_points", Value(points));
    out.emplace_back("weather_zones", Value(zones));
    return CommandResult::success(Value(std::move(out)));
}

constexpr CommandParam kOcean[] = {{"preset", "string", "Calm, Tropical, Moonlit, Swell, Storm, Hurricane or Custom", false}, {"level", "number", "the sea level (the entity's y)", false},
                                   {"tier", "string", "the water and weather tier: Auto (the Weather's, then the profile's), Low, Medium or High", false}, {"seed", "number", "the sea's seed", false}, {"weather", "string", "Follow (the Weather's wind) or Manual", false},
                                   {"wind_speed", "number", "m/s (Custom)", false}, {"wind_direction", "number", "degrees the waves run towards", false}, {"render_distance", "number", "m to the drawn surface's edge", false},
                                   {"surf_height", "number", "shore surf: m of the breaking wave, 0 none (manual 37, \"Shore surf\")", false}, {"surf_wavelength", "number", "shore surf: m between crests", false},
                                   {"surf_speed", "number", "shore surf: m/s of the crests", false}, {"surf_band", "number", "shore surf: m of the breaking band", false},
                                   {"surf_reach", "number", "shore surf: m up the beach the swash runs", false}, {"surf_foam", "number", "shore surf: foam gain, 0 to 4", false},
                                   {"surf_variation", "number", "shore surf: 0 to 1, how much the waves differ", false}, {"surf_breakup", "number", "shore surf: 0 to 1, how far the foam breaks up", false},
                                   {"surf_channels", "number", "shore surf: 0 to 1, how far the sheet drains in channels", false}, {"surf_drying", "number", "shore surf: s the wet sand dries in, 0 by the period", false},
                                   {"caustics", "number", "underwater: 0 to 1, the light the waves focus on the ground (manual 37, \"Under water\")", false}, {"shafts", "number", "underwater: 0 to 1, shafts of sunlight", false},
                                   {"underwater_distortion", "number", "underwater: 0 to 1, how far the picture sways", false},
                                   {"name", "string", "a new ocean entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kWater[] = {{"id", "string", "the entity (default: the primary); a river's has a Spline", false}, {"kind", "string", "Lake (default) or River", false},
                                   {"position", "array", "[x, y, z]: a new lake entity there instead", false}, {"size", "array", "lake: [x, y, z] box, its top face the surface (default: fitted)", false},
                                   {"flow", "array", "lake: [x, z] m/s drift", false}, {"flow_speed", "number", "river: m/s downstream", false}, {"width", "number", "river: m of a new ribbon (default 4)", false},
                                   {"depth", "number", "river: m below the ribbon", false}, {"clarity", "number", "m of visibility", false}, {"roughness", "number", "0.02 to 0.5", false}, {"foam", "number", "0 to 4", false},
                                   {"surf_height", "number", "lake shore surf: m of the breaking wave, 0 none (manual 37, \"Shore surf\")", false}, {"surf_wavelength", "number", "shore surf: m between crests", false},
                                   {"surf_speed", "number", "shore surf: m/s of the crests", false}, {"surf_band", "number", "shore surf: m of the breaking band", false},
                                   {"surf_reach", "number", "shore surf: m up the beach the swash runs", false}, {"surf_foam", "number", "shore surf: foam gain, 0 to 4", false},
                                   {"surf_variation", "number", "shore surf: 0 to 1, how much the waves differ", false}, {"surf_breakup", "number", "shore surf: 0 to 1, how far the foam breaks up", false},
                                   {"surf_channels", "number", "shore surf: 0 to 1, how far the sheet drains in channels", false}, {"surf_drying", "number", "shore surf: s the wet sand dries in, 0 by the period", false},
                                   {"caustics", "number", "underwater: 0 to 1, the light the waves focus on the ground (manual 37, \"Under water\")", false}, {"shafts", "number", "underwater: 0 to 1, shafts of sunlight", false},
                                   {"underwater_distortion", "number", "underwater: 0 to 1, how far the picture sways", false},
                                   {"name", "string", "a new lake entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kFallSet[] = {{"id", "string", "the river (default: the primary)", false}, {"falls", "bool", "whether its steep drops become waterfalls", false},
                                     {"foam", "number", "0 to 4: the foam in the pool, 0 off", false}, {"spray", "number", "0 to 4: the drops thrown up at the foot, 0 off", false},
                                     {"mist", "number", "0 to 4: the haze over the foot, 0 off", false}, {"wet", "number", "0 to 4: the wet rock beside the water, 0 off", false},
                                     {"sound", "bool", "the river's AudioSource plays from the foot of its nearest fall", false}};
constexpr CommandParam kFallInfo[] = {{"id", "string", "one river (default: all of the scene)", false}};
constexpr CommandParam kExcluder[] = {{"id", "string", "the entity (default: the primary)", false}, {"position", "array", "[x, y, z]: a new entity there instead", false},
                                      {"waters", "string", "Sea (new box or mask), All (new mesh) or Off (flood)", false},
                                      {"hull", "string", "Preview returns the proposed outline and three SVG views. Pass its preview id to accept, or Cancel", false},
                                      {"shape", "string", "Box (default), Mesh or Mask", false}, {"size", "array", "[x, y, z] m of a box; a mask's rectangle in x and z, its height range in y", false},
                                      {"center", "array", "[x, y, z] m from the entity", false}, {"mesh", "string", "a closed mesh or an open hull: a model's path relative to assets/ or an id (default: the mesh the entity draws)", false},
                                      {"mask", "string", "a texture seen from above, dry where its red is half or more: its path relative to assets/ or its id", false}, {"name", "string", "a new entity's name", false},
                                   {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kExcluderMask[] = {{"id", "string", "the volume (default: the primary): its box says where", false}, {"all", "bool", "one new volume per basin of the world instead, replacing those of an earlier run", false},
                                          {"area", "array", "all: [x0, z0, x1, z1] m instead of the whole terrain", false}, {"level", "number", "m, the sea's level (default: the Ocean's)", false},
                                          {"grow", "number", "m the mask reaches into the higher ground around (default 12)", false}, {"min_area", "number", "m2: smaller hollows stay (default 16)", false},
                                          {"open", "bool", "ground below the level that reaches the area's edge counts as well", false}, {"folder", "string", "the masks' folder below assets/ (default water/masks)", false}};
constexpr CommandParam kBuoyant[] = {{"id", "string", "the entity (default: the primary)", false}, {"points", "number", "4, 6 (default) or 8 points on the hull", false},
                                     {"fill", "number", "the share of the hull's box the points' spheres make (default 0.6)", false}, {"density", "number", "kg per cubic metre of the water", false},
                                     {"roll_limit", "number", "degrees; 0 none", false}, {"mass", "number", "kg of a new rigid body; 0: from its density", false}};
constexpr CommandParam kWeather[] = {{"preset", "string", "Clear, Scattered, Overcast, Rain, Storm or Custom", false}, {"target", "string", "the preset a transition blends towards", false},
                                     {"transition_seconds", "number", "0: none", false}, {"transition_start", "number", "the simulation step it starts at", false}, {"wind_speed", "number", "m/s (Custom)", false},
                                     {"wind_direction", "number", "degrees", false}, {"gustiness", "number", "0 steady to 1, gusts double the mean (Custom)", false},
                                     {"gust_size", "number", "m between the gust fronts that travel over the ground, 2 to 1000 (40)", false},
                                     {"gust_shelter", "number", "how much hills shelter from the gusts and ridges take more, 0 to 1 (1)", false},
                                     {"rain", "number", "0 to 1 (Custom)", false}, {"fog_density", "number", "the haze per metre (Custom)", false},
                                     {"fog_layer_density", "number", "the low fog layer per metre at sea level, 0.0039: 1 km visibility (makes the weather Custom unless preset is given)", false},
                                     {"fog_layer_height", "number", "m, the fog layer's scale height (default 150)", false}, {"fog_layer_albedo", "number", "0 to 1, the share of the layer's extinction that scatters", false},
                                     {"cloud_coverage", "number", "0 to 1 (Custom)", false}, {"cloud_type", "number", "0 stratus, 1/3 stratocumulus, 2/3 cumulus, 1 cumulonimbus (Custom)", false},
                                     {"cloud_altitude", "number", "m, the base of the clouds", false}, {"cloud_altitude_above", "string", "Sea (cloud_altitude counts from height 0) or Ground (from the valley under the clouds)", false},
                                     {"target_altitude", "number", "m, the base at the transition's end; -1: it stays", false}, {"cloud_thickness", "number", "m, a typical cumulus", false},
                                     {"cloud_day_rise", "number", "m the bases rise from the morning to 15:00", false}, {"cloud_spread", "number", "m between the lowest and the highest base of neighbouring clouds", false},
                                     {"cloud_terrain", "number", "0 to 1, how far mountains gather and lower the clouds (1)", false}, {"cloud_peaks", "number", "0 to 1, the share of the mountains' height in cloud (Custom)", false},
                                     {"second_coverage", "number", "0 to 1, the cover of a second layer of clouds; 0: none", false}, {"second_density", "number", "0 to 1", false},
                                     {"second_altitude", "number", "m, the second layer's base", false}, {"second_thickness", "number", "m, a typical cumulus of the second layer", false},
                                     {"second_type", "number", "the second layer's type as cloud_type", false},
                                     {"cloud_tier", "string", "Auto, Layer, Volumetric or Off", false},
                                     {"tier", "string", "the water and weather tier: Auto (the profile's), Low, Medium or High", false},
                                     {"sun_shadow", "string", "Mean (the cover's lighting) or Disc (full shadows under a clear sun disc)", false},
                                     {"cloud_shading", "string", "Shell or Volume (the outlines break into lobes)", false},
                                     {"cloud_form", "string", "Types (the cloud types' map) or Field (the one form of before)", false},
                                     {"rain_source", "string", "Clouds (a broken sky rains under its large clouds, a closed one everywhere) or Everywhere", false},
                                     {"fog_source", "string", "whose fog lies over the surfaces: Weather (its haze, fog layer and mist) or Environment (the scene's own fog, under the same rain)", false},
                                     {"cloud_light", "number", "multiplies the volumetric clouds' own light, 0 to 4 (1)", false},
                                     {"sun_light_scale", "number", "multiplies the frame's directional sun light without rekeying the sky table or IBL bake, 0 to 4 (1)", false},
                                     {"mist_setting", "string", "a ready mist: Thin Haze, Morning Fog or Thick Valley Fog; the mist values given beside it count", false},
                                     {"mist", "number", "strength of the mist over water and in low ground, 0 to 1 (0: none)", false}, {"mist_density", "number", "extinction per metre near the ground (0.0009)", false},
                                     {"mist_height", "number", "m it rises (120)", false}, {"mist_start", "number", "m above the ground the mist's base stands (0)", false},
                                     {"mist_gather", "number", "0 follows the ground, 1 pools in the low ground and over water (1)", false}, {"mist_patches", "number", "0 closed, 1 drawn back to the water (0)", false},
                                     {"mist_patch_size", "number", "m, the extent of a bank (520)", false}, {"mist_softness", "number", "0 a body of fog with a level, 1 a haze that thins out with the height (1)", false},
                                   {"name", "string", "a new weather entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kSnow[] = {{"amount", "number", "0 none to 1 closed: the share of level ground it covers above the height", false}, {"height", "number", "m in the world, from which the whole amount lies", false},
                                  {"height_band", "number", "m below the height over which it thins out (default 80)", false}, {"slope", "number", "degrees of the steepest face it lies on, 10 to 90 (default 50)", false},
                                  {"wind_direction", "number", "degrees the wind blew towards while it fell (default for new snow: the Weather's)", false},
                                  {"name", "string", "a new snow entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kWetness[] = {{"level", "number", "0 dry to 1 wet through: the film on what stands in the open", false}, {"water", "number", "0 to 1: how far the puddles are filled", false},
                                     {"puddles", "number", "0 to 1: the share of level ground that lies under water once they are full (default 0.35)", false}, {"drying", "number", "how fast the ground dries, 1 as in nature, 0 never (default 1)", false},
                                     {"zone", "string", "a weather zone's local id: the wetness inside it (default: the world's)", false},
                                     {"name", "string", "a new wetness entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kSky[] = {{"time_of_day", "number", "hours at step 0", false}, {"day_length_minutes", "number", "real minutes of a day; 0 holds the hour", false},
                                 {"sun_by_location", "bool", "Real Place uses latitude and day of year with noon at 12 solar time.", false},
                                 {"latitude", "number", "Degrees north (-90 to 90).", false}, {"day_of_year", "number", "1 to 365, no leap day.", false},
                                 {"north_degrees", "number", "North from -Z towards +X in degrees.", false}, {"mirror_east", "bool", "East is left when facing north.", false},
                                 {"sun_azimuth", "number", "degrees", false}, {"sun_peak_elevation", "number", "degrees at noon", false}, {"exposure_ev100", "number", "EV100", false},
                                 {"turbidity", "number", "aerosol amount", false}, {"rayleigh", "number", "air density, the blue (0 to 10)", false}, {"ozone", "number", "ozone absorption (0 to 10)", false},
                                 {"aerosol_height", "number", "m, the aerosol's scale height (100 to 20000)", false}, {"aerosol_anisotropy", "number", "the aerosol's g, 0 to 0.95", false},
                                 {"aerosol_albedo", "number", "the aerosol's scattering share, 0 to 1", false}, {"aerosol_tint", "array", "[r, g, b] times the aerosol's scattering", false},
                                 {"moon_phase", "number", "0 new, 0.25 first quarter, 0.5 full, 0.75 last quarter", false}, {"night_sky", "bool", "the stars, the Milky Way and the airglow", false},
                                 {"airglow", "number", "cd/m2 of the moonless zenith (0 to 0.01)", false}, {"milky_way", "number", "times the Milky Way's band (0 hides it)", false},
                                 {"moon_angular_diameter", "number", "degrees of the moon's disc, 0 as the sun's (0 to 20)", false}, {"moon_disc", "number", "times the disc's luminance, its light on the ground stays (0 to 4)", false},
                                 {"moon_disc_white", "number", "the disc's brightest point in multiples of the white of the camera's exposure, 0 off (0 to 64)", false},
                                 {"moon_sky", "number", "the moon's share of the sky's and the haze's scattering, its light on the ground stays (0 to 1)", false},
                                 {"moon_face", "string", "a texture across the moon's disc: its id or its path under assets/, empty for the built-in maria", false},
                                 {"sun", "string", "the directional light the sky aims (default: the first one)", false},
                                   {"name", "string", "a new sky entity's name", false}, {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kSample[] = {{"position", "array", "[x, y, z]", true}, {"seconds", "number", "simulated seconds (default 0)", false}, {"hz", "number", "steps per second (default 30)", false}};
#define JAGE_ZONE_VALUES                                                                                                                                              \
    {"shape", "string", "Box (default) or Sphere", false}, {"size", "array", "[x, y, z] m, the box's edges (default [400, 200, 400])", false},                     \
    {"radius", "number", "m, the sphere's (default 200)", false}, {"blend", "number", "m inside the surface the values blend over (default 50)", false},             \
    {"priority", "number", "overlapping zones: the higher blends last and wins", false}, {"preset", "string", "Clear, Scattered, Overcast, Rain, Storm or Custom", false},    \
    {"wind_speed", "number", "m/s (Custom; the sea under the zone follows it)", false}, {"wind_direction", "number", "degrees", false},                               \
    {"gustiness", "number", "0 to 1 (Custom)", false}, {"rain", "number", "0 to 1 (Custom)", false}, {"fog_density", "number", "the haze per metre (Custom)", false},    \
    {"fog_layer_density", "number", "the fog layer per metre at sea level (Custom; the world's height)", false},                                                     \
    {"cloud_coverage", "number", "0 to 1 (Custom)", false}, {"cloud_density", "number", "0 to 1 (Custom)", false}, {"cirrus", "number", "0 to 1 (Custom)", false},    \
    {"sun_light_scale", "number", "multiplies the frame's directional sun light inside the zone, 0 to 4 (1; every preset)", false},                                   \
    {"cloud_altitude", "number", "m, the base of the clouds over the zone; -1: the world's", false}, {"target_altitude", "number", "m, the base at the transition's end; -1: it stays", false}, \
    {"cloud_terrain", "number", "0 to 1, how far mountains gather and lower the clouds over the zone; -1: the world's", false},                                       \
    {"cloud_peaks", "number", "0 to 1, the share of the mountains' height in cloud over the zone; -1: the world's", false},                                           \
    {"mist", "number", "strength of the mist inside the zone, 0 to 1 (0: none; below 0, the default: the world's)", false}, {"mist_patches", "number", "0 an even sheet, 1 torn banks (0.8)", false},     \
    {"mist_patch_size", "number", "m, the extent of a bank (520)", false},                                                                                             \
    {"target", "string", "the preset the zone's transition blends towards", false}, {"transition_seconds", "number", "0: none", false},                             \
    {"transition_start", "number", "the simulation step the zone's transition starts at", false}
constexpr CommandParam kZoneAdd[] = {{"position", "array", "[x, y, z] of the zone's centre (default the origin)", false}, JAGE_ZONE_VALUES, {"name", "string", "the new entity's name", false},
                                   {"entity", "string", "the new entity's local id (a replay passes the logged one)", false}, {"stable", "string", "the new entity's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kZoneSet[] = {{"id", "string", "the zone's entity (default: the primary)", false}, {"position", "array", "[x, y, z]: moves the zone", false}, JAGE_ZONE_VALUES};
#undef JAGE_ZONE_VALUES
}  // namespace

std::string weather_land_line(Session& s) {
    ecs::World* shown = scene_view(s).shown_world();
    if (shown == nullptr || wt::find_weather(*shown) == nullptr) return {};
    return wt::cloud_ground(*shown) == nullptr ? std::string() : wt::cloud_land_line(wt::cloud_land_report(wt::cloud_moment(*shown, 0, 60).sky()));
}

void refresh_weather_land_line(Session& s, ui::Element& root) {
    ui::Element* line = root.find("inspector-weather-land");
    if (line == nullptr) return;
    if (const std::string text = weather_land_line(s); line->text() != text) line->set_text(text);
}

bool live_world_has_sky(Session& s) {
    const OpenDocument* shown = s.active();
    ecs::World* world = s.playing() ? s.world() : shown != nullptr && s.in_edited_world(shown->name) ? scene_view(s).shown_world() : nullptr;
    if (world == nullptr) return false;
    ecs::Query skies(*world, ecs::QueryDesc{{ecs::type_id<wt::Sky>()}, {}, {}, {}, true});
    return skies.any() || wt::has_regions(*world);
}

bool documents_lack_sky(Session& s) {
    if (s.playing()) return true;
    const OpenDocument* shown = s.active();
    if (shown == nullptr || shown->doc == nullptr || shown->doc->is_prefab()) return false;
    const PrefabsNow prefabs(s);
    std::set<std::string, std::less<>> seen;
    const bool streamed = s.in_edited_world(shown->name);
    return std::ranges::none_of(s.documents(), [&](const std::unique_ptr<OpenDocument>& open) {
        return open->doc != nullptr && (open.get() == shown || (streamed && s.in_edited_world(open->name))) && holds_sky(*open->doc, prefabs.load, seen);
    });
}

void add_weather_sky_notice(Session& s, ui::Element& card) {
    const bool on = !s.playing();
    add_card_notice(s, card, "weather-no-sky", no_sky_line(fog_source_of(s)),
                    {.id = "weather-set-sky", .text = "Set Sky", .tooltip = on ? "Adds a Sky at 10:00. It takes over the sun, so light and shadows change" : "not available in play mode",
                     .command = "sky.set", .on = on});
}

void refresh_weather_sky_notice(Session& s, ui::Element& root) {
    ui::Element* row = root.find("weather-no-sky");
    if (row == nullptr || row->children().empty()) return;
    if (const std::string_view text = no_sky_line(fog_source_of(s)); row->children().front()->text() != text) row->children().front()->set_text(text);
}

void link_water_editor_commands() noexcept { wa::link_water_components(); wt::link_weather_components(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("ocean.add", "Add Ocean", "Water", "", "gives the world its FFT ocean or edits it: preset, sea level, tier, seed and the weather link (manual 37)", kOcean, &ocean_add, true, true, true, None);
JAGE_EDITOR_COMMAND("water.add", "Add Water", "Water", "", "makes an entity a lake (its box's top face) or, on a spline, a river on its sweep's ribbon; with a position a new lake (manual 37)", kWater, &water_add, true, true, true, None);
JAGE_EDITOR_COMMAND("water.outline", "Edit Lake Outline", "Water", "", "set or edit a closed shoreline and islands on a lake (manual 37)", kOutline, &water_outline, true, true, true, None);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "lake-outline", "Edit Lake Outline", "water.outline", &outline_action);
JAGE_EDITOR_COMMAND("water.fall.set", "Set Waterfall", "Water", "", "switches a river's waterfalls, their foam, spray, mist, wet rock and place of sound (manual 37)", kFallSet, &fall_set, true, true, true, None);
JAGE_EDITOR_COMMAND("water.fall.info", "Waterfall Info", "Water", "", "the waterfalls of the scene's rivers: edge, landing, height, widths, speeds, water, pool and what the foot throws up", kFallInfo, &fall_info, true, true, false, None);
JAGE_EDITOR_COMMAND("water.excluder.add", "Add Water Excluder", "Water", "", "keeps water out of a box, mesh or mask, closing a single top rim on a hull (manual 37, \"Dry volumes\")", kExcluder, &excluder_add, true, true, true, None);
JAGE_EDITOR_COMMAND("water.excluder.mask", "Mask Water From Ground", "Water", "", "makes a dry volume's mask from the terrain: the ground below the sea that higher ground encloses inside its box, or with all one volume per basin in the world's document; one undo step", kExcluderMask, &excluder_mask, true, true, true, None);
JAGE_EDITOR_SESSION_HOOK(.name = "dry-volumes", .project_opened = &bind_dry, .asset_events = &dry_assets_changed, .project_closing = &release_dry);
JAGE_EDITOR_INSPECTOR_ACTION("MeshRenderer", "water-hull", "Add Water Excluder", "water.excluder.add", &hull_action);
JAGE_EDITOR_INSPECTOR_ACTION("WaterExcluder", "water-excluder-mask", "Mask From Ground", "water.excluder.mask", &mask_action);
JAGE_EDITOR_COMMAND("buoyant.add", "Make Buoyant", "Water", "", "floats a body on 4, 6 or 8 buoyancy points fitted to its collider, adding a dynamic rigid body and a box collider where it has none", kBuoyant, &buoyant_add, true, true, true, None);
JAGE_EDITOR_COMMAND("water.bank", "Lay Bank", "Water", "", "lay the whole bank from a shared rule and keep hand edits (manual 37)", kBank, &bank_command, true, true, true, None);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "bank-mountain", "Mountain Stream", "water.bank", &bank_action<0>);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "bank-meadow", "Meadow River", "water.bank", &bank_action<1>);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "bank-lake", "Lake Shore", "water.bank", &bank_action<2>);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "bank-quay", "Built Quay", "water.bank", &bank_action<3>);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "bank-lay", "Lay Bank", "water.bank", &bank_action<4>);
JAGE_EDITOR_COMMAND("water.flow.bake", "Bake River Flow", "Water", "", "creates or updates the river's flow field and replays its painted corrections", kFlowBake, &flow_bake, true, true, true, None);
JAGE_EDITOR_COMMAND("water.flow.write", "Write River Flow", "Water", "", "writes and assigns a river flow file from velocities and optional white water, replacing any bake and strokes", kFlowWrite, &flow_write, true, true, true, None);
JAGE_EDITOR_COMMAND("water.flow.paint", "Paint River Flow", "Water", "", "paints a radial correction in world metres on the baked river current", kFlowPaint, &flow_paint, true, true, true, None);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "river-flow", "Bake River Flow", "water.flow.bake", &bake_action);
JAGE_EDITOR_INSPECTOR_ACTION("Water", "river-flow-stale", "Flow Out of Date: Rebake", "water.flow.bake", &stale_action);
JAGE_EDITOR_COMMAND("water.sample", "Sample Water", "Water", "", "the water surface over a point at a simulated time as play mode sees it: height, depth, normal, flow and the surface's entity", kSample, &water_sample, true, true, false, None);
JAGE_EDITOR_COMMAND("water.info", "Water Info", "Water", "", "the ocean's preset, level, significant wave height and tier, the lakes, rivers and buoyant bodies, the weather with its tier, the lying snow and the sky", {}, &water_info, true, true, false, None);
JAGE_EDITOR_COMMAND("region.add", "Add Environment Region", "Water", "", "creates and selects a polygon with a local sky, weather, lighting and post profile", kRegionAdd, &region_add, true, true, true, None);
JAGE_EDITOR_COMMAND("region.set", "Set Environment Region", "Water", "", "edits the polygon or look of the selected region or the given id", kRegionSet, &region_set, true, true, true, None);
JAGE_EDITOR_COMMAND("region.sample", "Sample Environment Regions", "Water", "", "resolves the camera environment and the region shares at a world position", kSample, &region_sample, true, true, false, None);
JAGE_EDITOR_COMMAND("weather.set", "Set Weather", "Water", "", "gives the world its weather or edits it: preset, a transition to a target, wind, rain, fog, clouds (manual 38)", kWeather, &weather_set, true, true, true, None);
JAGE_EDITOR_INSPECTOR_ACTION("Weather", "mist-thin-haze", "Mist: Thin Haze", "weather.set", &mist_action<0>);
JAGE_EDITOR_INSPECTOR_ACTION("Weather", "mist-morning-fog", "Mist: Morning Fog", "weather.set", &mist_action<1>);
JAGE_EDITOR_INSPECTOR_ACTION("Weather", "mist-thick-valley-fog", "Mist: Thick Valley Fog", "weather.set", &mist_action<2>);
JAGE_EDITOR_COMMAND("snow.set", "Set Lying Snow", "Water", "", "lays snow on the world or edits it: the amount, the height it lies from, the steepest face and the wind that drove it; a material's lying_snow keeps it off (manual 38)", kSnow, &snow_set, true, true, true, None);
JAGE_EDITOR_COMMAND("wetness.set", "Set Wetness", "Water", "", "gives the world, or one weather zone, the wetness its rain leaves on what stands in the open, or edits it: the film, how full the puddles stand, how much ground they take and how fast it dries; a material's rain_wetness keeps it off (manual 38)", kWetness, &wetness_set, true, true, true, None);
JAGE_EDITOR_COMMAND("weather.zone.add", "Add Weather Zone", "Water", "", "a box or sphere of its own weather (wind, sea state, fog, rain, clouds) that blends into the world's at its edge; it starts as the world's weather (manual 38)", kZoneAdd, &zone_add, true, true, true, None);
JAGE_EDITOR_COMMAND("weather.zone.set", "Set Weather Zone", "Water", "", "edits a weather zone: its shape, blend width, priority, position, preset or values and its transition (manual 38)", kZoneSet, &zone_set, true, true, true, None);
JAGE_EDITOR_COMMAND("weather.sample", "Sample Weather", "Water", "", "the weather at a point at a simulated time as play mode resolves it, the zones over the point blended in, with their weights, and the wind there with the gust front over it", kSample, &weather_sample, true, true, false, None);
JAGE_EDITOR_COMMAND("sky.set", "Set Sky", "Water", "", "gives the world its sky or edits it: time of day, day length, the free arc or a real place, exposure, the air's and the aerosol's parameters, the moon's phase and the night sky, the directional light it aims (manual 38)", kSky, &sky_set, true, true, true, None);
