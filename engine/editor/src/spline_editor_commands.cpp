// Splines in the editor (manual 36, "Editor"): a curve, its control points, the sweep, the array and the corridor as undoable document
// edits; each one is a `jage edit` and MCP command.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/spline/mouth.hpp"
#include "jage/spline/spline.hpp"
#include "jage/weather/regions.hpp"
#include "jage/spline/terrain.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/region.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/lake.hpp"
#include "spline_tool.hpp"
#include "jage/water/water.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/viewport.hpp"
#include "corridor_follow.hpp"
#include "corridor_live.hpp"
#include "corridor_plants.hpp"
#include "in_document.hpp"
#include "terrain_edit.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace sp = jage::spline;

constexpr std::size_t kMaxPoints = 4096;

enum class Got { Absent, Ok, Bad };

Got vector_arg(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->is_null()) return Got::Absent;
    if (v->type() != Type::Array || v->as_array().size() != n) return Got::Bad;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number()) return Got::Bad;
        out[i] = v->as_array()[i].as_double();
        if (!std::isfinite(out[i])) return Got::Bad;
    }
    return Got::Ok;
}
Value vec(double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); }
Value number_array(const std::vector<double>& v) { Array a; for (const double d : v) a.emplace_back(Value(d)); return Value(std::move(a)); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
std::string hex16(std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); return buf; }
std::string lower(std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
bool finite_arg(const CommandArgs& a, const char* key) { return a.get(key) == nullptr || (a.get(key)->is_number() && std::isfinite(a.get(key)->as_double())); }

scene::LocalId id_arg(Session& s, const CommandArgs& a, const char* key = "id") {
    const std::string v = a.str(key);
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}
const Value* component(const scene::Entity& e, std::string_view type) {
    const auto it = e.components.find(std::string(type));
    return it != e.components.end() ? &it->second : nullptr;
}
template <class T> bool read_component(const scene::Entity& e, std::string_view type, T& out) {
    const Value* v = component(e, type);
    const schema::Type* st = schema::find_type(type);
    if (v == nullptr || st == nullptr) return false;
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*st, *v, &out, issues, scene::scene_ref_codec());
    return true;
}
template <class T> Value component_value(std::string_view type, const T& c) {
    return schema::to_json(*schema::find_type(type), &c, scene::scene_ref_codec());
}
Value validations_value(const std::vector<sp::Validation>& v) {
    Array a;
    for (const sp::Validation& x : v) a.emplace_back(Value(Object{{"code", Value(x.code)}, {"message", Value(x.message)}}));
    return Value(std::move(a));
}
// Warnings keep the edit; every other validation refuses it.
bool is_warning(const sp::Validation& v) { return v.code == "spacing-out-of-band" || v.code == "position-out-of-range"; }
std::string refusal(const std::vector<sp::Validation>& v) {
    std::string out;
    for (const sp::Validation& x : v) if (!is_warning(x)) out += (out.empty() ? "" : " ") + x.message;
    return out;
}
std::vector<sp::Validation> warnings_of(const std::vector<sp::Validation>& v) {
    std::vector<sp::Validation> out;
    for (const sp::Validation& x : v) if (is_warning(x)) out.push_back(x);
    return out;
}

// The entity a command acts on, with its Spline read from the document.
struct Subject {
    bool shore = false;
    std::size_t ring = 0;
    scene::LocalId id;
    const scene::Entity* entity = nullptr;
    sp::Spline spline;
};
bool subject_of(Session& s, const CommandArgs& a, Subject& out, std::string& error) {
    out.id = id_arg(s, a);
    out.entity = s.active()->doc->find(out.id);
    if (out.entity == nullptr) { error = "no entity " + out.id.str(); return false; }
    if (a.command == "spline.point.move" || a.command == "spline.point.add" || a.command == "spline.point.remove") {
        out.shore = lake_control_points(s, *out.entity, out.spline, out.ring);
        if (out.shore) return true;
    }
    if (!read_component(*out.entity, "Spline", out.spline)) { error = "entity " + out.id.str() + " has no Spline: run spline.add first"; return false; }
    return true;
}
sp::Curve curve_of(const sp::Spline& spline) { return sp::Curve::from(spline); }
Value point_value(const sp::Vec3& p) { return vec(static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)); }

bool parse_points(const Value* v, sp::Spline& spline, std::string& error) {
    if (v == nullptr || v->type() != Type::Array) { error = "points: [[x, y, z], ...]"; return false; }
    if (v->as_array().size() > kMaxPoints) { error = "points: at most " + std::to_string(kMaxPoints); return false; }
    spline.points.clear();
    for (const Value& p : v->as_array()) {
        double xyz[3];
        if (vector_arg(&p, xyz, 3) != Got::Ok) { error = "points: each point is [x, y, z] with finite numbers"; return false; }
        spline.points.push_back(sp::Vec3{static_cast<float>(xyz[0]), static_cast<float>(xyz[1]), static_cast<float>(xyz[2])});
    }
    return true;
}
bool enough_points(const sp::Spline& spline, std::string& error) {
    const std::size_t need = spline.closed ? 3 : 2;
    if (spline.points.size() >= need) return true;
    error = std::string(spline.closed ? "a closed spline" : "a spline") + " needs at least " + std::to_string(need) + " points, not " + std::to_string(spline.points.size());
    return false;
}

// A hex id as given, or the id of the asset at a path relative to assets/ (for a model, the sub-asset `sub_prefix` + `sub_name`, else the first one with the prefix).
Got asset_arg(Session& s, const Value* v, std::string_view sub_prefix, std::string_view sub_name, std::uint64_t& id, std::string& error) {
    if (v == nullptr || v->is_null()) return Got::Absent;
    if (v->type() != Type::String) { error = "an asset is a path relative to assets/ or a 16-digit hex id"; return Got::Bad; }
    const std::string text = v->as_string();
    if (text.empty()) { id = 0; return Got::Ok; }
    const bool hex = text.size() == 16 && std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
    if (hex) { id = assets::AssetId::parse(text).value; return Got::Ok; }
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "the project's asset database did not open"; return Got::Bad; }
    const auto rec = db->find_path(text);
    if (rec == nullptr) { error = "no asset at " + text + " (a path relative to assets/)"; return Got::Bad; }
    if (sub_prefix.empty()) { id = rec->id.value; return Got::Ok; }
    const std::string want = std::string(sub_prefix) + std::string(sub_name);
    for (const assets::SubAsset& sub : rec->subassets) {
        if (!sub_name.empty() ? sub.name == want : sub.name.starts_with(sub_prefix)) { id = sub.id.value; return Got::Ok; }
    }
    error = text + " has no " + (sub_name.empty() ? std::string(sub_prefix) + "*" : want) + " sub-asset";
    return Got::Bad;
}

CommandResult commit(Session& s, scene::LocalId id, std::vector<scene::Command> batch, Object extra, std::shared_ptr<scene::UndoEffect> effect = nullptr) {
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), false, std::move(effect));
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o = std::move(extra);
    o.emplace(o.begin(), "id", Value(id.str()));
    o.emplace_back("edits", whole(s.edit_count()));
    return CommandResult::success(Value(std::move(o)));
}
void add_transform(const Session& s, std::vector<scene::Command>& batch, const scene::Entity& e, scene::LocalId id) {
    if (!entity_has(s, e, "Transform")) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
}

// ---- spline.add --------------------------------------------------------------------------------------------------------------

CommandResult spline_add(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    sp::Spline spline;
    spline.points.clear();
    std::string error;
    if (a.get("points") != nullptr) { if (!parse_points(a.get("points"), spline, error)) return CommandResult::fail(error); }
    else { spline.points.push_back(sp::Vec3{0, 0, 0}); spline.points.push_back(sp::Vec3{10, 0, 0}); }
    spline.closed = a.flag("closed");
    if (!finite_arg(a, "tension") || !finite_arg(a, "samples_per_segment")) return CommandResult::fail("tension and samples_per_segment are numbers");
    if (a.get("tension") != nullptr) spline.tension = static_cast<float>(std::clamp(a.num("tension"), 0.0, 1.0));
    if (a.get("samples_per_segment") != nullptr) spline.samples_per_segment = static_cast<std::uint32_t>(std::clamp(a.num("samples_per_segment"), 4.0, 512.0));
    if (!enough_points(spline, error)) return CommandResult::fail(error);
    double pos[3] = {0, 0, 0};
    if (vector_arg(a.get("position"), pos, 3) == Got::Bad) return CommandResult::fail("position: [x, y, z]");
    Object extra{{"points", whole(spline.points.size())}, {"length", Value(curve_of(spline).length())}};
    // an existing entity is equipped in place
    if (!a.str("entity").empty()) {
        const scene::LocalId id = a.str("entity") == "primary" ? s.primary() : scene::LocalId::parse(a.str("entity"));
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no entity " + id.str());
        std::vector<scene::Command> batch{scene::cmd_set_component(id, "Spline", component_value("Spline", spline))};
        add_transform(s, batch, *e, id);
        return commit(s, id, std::move(batch), std::move(extra));
    }
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : id_arg(s, a, "parent");
    if (parent.valid() && d.find(parent) == nullptr) return CommandResult::fail("no parent " + parent.str());
    const scene::LocalId id = a.str("id").empty() ? d.next_id() : scene::LocalId::parse(a.str("id"));
    if (!id.valid() || d.find(id) != nullptr) return CommandResult::fail("id: " + a.str("id") + " is not a free local id");
    const std::uint64_t stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
    scene::Command create = scene::cmd_create(a.str("name", "Spline"), parent, 0xFFFFFFFFu, id);
    create.stable = stable;
    scene::Transform t;
    t.position = sp::Vec3{static_cast<float>(pos[0]), static_cast<float>(pos[1]), static_cast<float>(pos[2])};
    std::vector<scene::Command> batch{create, scene::cmd_set_component(id, "Transform", component_value("Transform", t)), scene::cmd_set_component(id, "Spline", component_value("Spline", spline))};
    CommandResult r = commit(s, id, std::move(batch), std::move(extra));
    if (!r.ok) return r;
    const Value at(s.select_created(id).str());
    r.value.set("id", at);
    // the log records the ids this run assigned so a replay reproduces the files
    Object o = a.params.as_object();
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "id" || kv.first == "stable"; }), o.end());
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("stable", Value(hex16(stable)));
    r.value.as_object().emplace_back("created", at);
    r.resolved = Value(std::move(o));
    return r;
}

// ---- control points ----------------------------------------------------------------------------------------------------------

// The widths and rolls of a sweep as numbers.
Value widths_value(const sp::SplineSweep& sweep) { Array a; for (const float w : sweep.widths) a.emplace_back(Value(static_cast<double>(w))); return Value(std::move(a)); }
Value rolls_value(const sp::SplineSweep& sweep) { Array a; for (const float r : sweep.rolls) a.emplace_back(Value(static_cast<double>(r))); return Value(std::move(a)); }

// A positive finite width in metres from `key`.
Got width_arg(const CommandArgs& a, const char* key, double& out) {
    if (a.get(key) == nullptr || a.get(key)->is_null()) return Got::Absent;
    if (!a.get(key)->is_number()) return Got::Bad;
    out = a.get(key)->as_double();
    return std::isfinite(out) && out > 0 ? Got::Ok : Got::Bad;
}

// The control points a command names: `indices` (each once, ascending) or `index`.
bool indices_arg(const CommandArgs& a, std::size_t count, std::vector<std::size_t>& out, std::string& error, const char* what) {
    out.clear();
    const auto bad = [&](double raw) { error = "index: 0 to " + std::to_string(count - 1) + ", not " + std::to_string(static_cast<long long>(raw)); return false; };
    if (const Value* list = a.get("indices"); list != nullptr && !list->is_null()) {
        if (list->type() != Type::Array || list->as_array().empty()) { error = "indices: [i, ...], the control points"; return false; }
        for (const Value& v : list->as_array()) {
            if (!v.is_number() || !std::isfinite(v.as_double())) { error = "indices: [i, ...], the control points"; return false; }
            if (v.as_double() < 0 || v.as_double() >= static_cast<double>(count)) return bad(v.as_double());
            out.push_back(static_cast<std::size_t>(v.as_double()));
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return true;
    }
    if (a.get("index") == nullptr || !finite_arg(a, "index")) { error = std::string("index: ") + what; return false; }
    if (a.num("index") < 0 || a.num("index") >= static_cast<double>(count)) return bad(a.num("index"));
    out.push_back(static_cast<std::size_t>(a.num("index")));
    return true;
}
Value index_list(const std::vector<std::size_t>& v) { Array a; for (const std::size_t i : v) a.emplace_back(whole(i)); return Value(std::move(a)); }

// Points as the document holds them, or as property values: a drag sets the field so its updates merge into one undo step.
Value points_value(const sp::Spline& spline) { Array a; for (const sp::Vec3& p : spline.points) a.emplace_back(point_value(p)); return Value(std::move(a)); }
Value floats_value(const schema::Buffer<float, sp::kInlinePoints>& list) { Array a; for (const float f : list) a.emplace_back(Value(static_cast<double>(f))); return Value(std::move(a)); }

// A drag's edits name the field (`merge` given), so its updates fold into one undo step; `merge` true joins the step before.
enum class Merge { None, Start, Join };
Merge merge_arg(const CommandArgs& a) { return a.get("merge") == nullptr || a.get("merge")->is_null() ? Merge::None : a.flag("merge") ? Merge::Join : Merge::Start; }

// The corridor's lists that hold one value per control point, by the name of the field.
using PointList = schema::Buffer<float, sp::kInlinePoints>;
// An older editor's ground read before an edit; written in the edit's own undo step.
struct Adoption { TerrainSubject at; terrain::StrokeEdit edit; bool any = false; };
bool adopt_before_edit(Session& s, Subject& sub, Adoption& out, std::string& error);
CommandResult commit_read(Session& s, scene::LocalId id, std::vector<scene::Command> batch, Object extra, Merge merge, Adoption& read);
struct CorridorList { const char* list; const char* one; PointList sp::SplineCorridor::*field; float sp::SplineCorridor::*everywhere = nullptr; };  // the value an empty list stands for; null: 0
constexpr CorridorList kCorridorLists[] = {{"widths", "width", &sp::SplineCorridor::widths, &sp::SplineCorridor::width}, {"depths", "depth", &sp::SplineCorridor::depths, &sp::SplineCorridor::depth}, {"shoulders", "shoulder", &sp::SplineCorridor::shoulders, &sp::SplineCorridor::shoulder},
                                           {"side_slopes", "side_slope", &sp::SplineCorridor::side_slopes, &sp::SplineCorridor::side_slope}, {"bowls", "bowl", &sp::SplineCorridor::bowls}, {"leans", "lean", &sp::SplineCorridor::leans},
                                           {"drops", "drop", &sp::SplineCorridor::drops}, {"bed_blends", "bed_blend", &sp::SplineCorridor::bed_blends, &sp::SplineCorridor::bed_blend},
                                           {"shoulder_blends", "shoulder_blend", &sp::SplineCorridor::shoulder_blends, &sp::SplineCorridor::shoulder_blend}, {"bank_blends", "bank_blend", &sp::SplineCorridor::bank_blends, &sp::SplineCorridor::bank_blend}};
using NameList = schema::Buffer<schema::StringId, sp::kInlinePoints>;
struct CorridorLayers { const char* list; const char* one; NameList sp::SplineCorridor::*field; schema::StringId sp::SplineCorridor::*everywhere; };
constexpr CorridorLayers kCorridorLayers[] = {{"bed_layers", "bed_layer", &sp::SplineCorridor::bed_layers, &sp::SplineCorridor::bed_layer}, {"shoulder_layers", "shoulder_layer", &sp::SplineCorridor::shoulder_layers, &sp::SplineCorridor::shoulder_layer},
                                              {"bank_layers", "bank_layer", &sp::SplineCorridor::bank_layers, &sp::SplineCorridor::bank_layer}};
// a waterfall's lists, one value per control point too
struct FallList { const char* list; const char* one; PointList water::WaterFall::*field; float everywhere; };
constexpr FallList kFallLists[] = {{"water", "water", &water::WaterFall::water, 1.0f}, {"strands", "strands", &water::WaterFall::strands, 0.5f}};
Value names_value(const NameList& list) { Array a; for (const schema::StringId n : list) a.emplace_back(Value(std::string(schema::intern_text(n)))); return Value(std::move(a)); }
std::optional<sp::SplineSweep> sweep_of(const scene::Entity& e) {
    sp::SplineSweep sweep;
    return read_component(e, "SplineSweep", sweep) ? std::optional<sp::SplineSweep>(std::move(sweep)) : std::nullopt;
}
// World metres x0 z0 x1 z1 the corridor can reach between two arc lengths of its curve in the world.
void band_box(const sp::Curve& curve, const sp::SplineCorridor& corridor, const sp::SplineSweep* sweep, double from, double to, double box[4]) {
    if (curve.empty()) return;
    const double lo = std::max(0.0, from), hi = std::min(to, curve.length()), reach = sp::corridor_reach(curve, corridor, sweep, lo, hi), step = std::max(0.25, reach / 4);
    for (double d = lo; d <= hi + step; d += step) {
        const sp::Vec3d q = curve.evaluate(std::min(d, hi)).position;
        const double wide = reach + step / 2;  // the curve bulges between two of these places
        box[0] = std::min(box[0], q.x - wide); box[1] = std::min(box[1], q.z - wide); box[2] = std::max(box[2], q.x + wide); box[3] = std::max(box[3], q.z + wide);
    }
}

// A point edit that keeps the sweep's widths and rolls one per point stores the sweep in the same undo step.
CommandResult store_points(Session& s, Subject& sub, const sp::Spline& edited, Object extra, const sp::SplineSweep* sweep = nullptr, Merge merge = Merge::None, const sp::SplineCorridor* corridor = nullptr,
                           const water::WaterFall* fall = nullptr) {
    Adoption read;
    if (sub.shore) {
        water::LakeOutline outline;
        if (!read_component(*sub.entity, "LakeOutline", outline)) return CommandResult::fail("lake outline missing");
        const auto first = sub.ring ? outline.islands[sub.ring - 1] : 0u;
        const auto old_count = sub.spline.points.size();
        if (edited.points.size() < 3) return CommandResult::fail("a shore or island needs at least three points");
        auto& points = outline.points;
        if (edited.points.size() > old_count) points.insert(points.begin() + first, {});
        else if (edited.points.size() < old_count)
            points.erase(points.begin() + first, points.begin() + static_cast<std::ptrdiff_t>(first + old_count - edited.points.size()));
        for (std::size_t i = 0; i < edited.points.size(); ++i) points[first + i] = {edited.points[i].x, edited.points[i].z};
        for (std::size_t i = sub.ring; i < outline.islands.size(); ++i)
            outline.islands[i] = static_cast<std::uint32_t>(outline.islands[i] - old_count + edited.points.size());
        const auto m = prefab_world_matrix(s, *s.active()->doc, sub.id);
        const auto shape = water::lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])});
        if (!shape.error.empty()) return CommandResult::fail(shape.error);
        auto data = component_value("LakeOutline", outline);
        extra.emplace_back("points", whole(edited.points.size()));
        if (merge != Merge::None)
            return commit_read(s, sub.id, {scene::cmd_set_property(sub.id, "LakeOutline", "points", *data.find("points"))}, std::move(extra), merge, read);
        return commit_read(s, sub.id, {scene::cmd_set_component(sub.id, "LakeOutline", std::move(data))}, std::move(extra), merge, read);
    }
    if (std::string error; !adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
    if (component(*sub.entity, "EnvironmentRegion") && !weather::valid_polygon({edited.points.data(), edited.points.size()}))
        return CommandResult::fail("An environment region needs distinct vertices enclosing area.");
    std::vector<scene::Command> batch;
    if (merge != Merge::None) batch.push_back(scene::cmd_set_property(sub.id, "Spline", "points", points_value(edited)));
    else batch.push_back(scene::cmd_set_component(sub.id, "Spline", component_value("Spline", edited)));
    if (sweep != nullptr) {
        batch.push_back(scene::cmd_set_component(sub.id, "SplineSweep", component_value("SplineSweep", *sweep)));
        extra.emplace_back("widths", widths_value(*sweep));
        extra.emplace_back("rolls", rolls_value(*sweep));
    }
    if (corridor != nullptr) batch.push_back(scene::cmd_set_component(sub.id, "SplineCorridor", component_value("SplineCorridor", *corridor)));
    if (fall != nullptr) batch.push_back(scene::cmd_set_component(sub.id, "WaterFall", component_value("WaterFall", *fall)));
    extra.emplace_back("points", whole(edited.points.size()));
    extra.emplace_back("length", Value(curve_of(edited).length()));
    return commit_read(s, sub.id, std::move(batch), std::move(extra), merge, read);
}

// The value a per-point list takes at a new point: on the curve at its distance, between neighbours their mean, at an end the end's.
template <class List> double inserted_value(const List& list, std::size_t slot, double on_curve) {
    if (on_curve == on_curve) return on_curve;
    if (slot == 0) return static_cast<double>(list.front());
    if (slot >= list.size()) return static_cast<double>(list.back());
    return (static_cast<double>(list[slot - 1]) + static_cast<double>(list[slot])) / 2;
}

bool takes_sweep_width(const sp::SplineCorridor& c);

CommandResult point_add(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    double xyz[3];
    const Got got_position = vector_arg(a.get("position"), xyz, 3);
    if (got_position == Got::Bad) return CommandResult::fail("position: [x, y, z] in the entity's space");
    if (got_position == Got::Absent && a.get("distance") == nullptr) return CommandResult::fail("pass position [x, y, z] or distance (metres along the curve)");
    if (!finite_arg(a, "distance") || !finite_arg(a, "index")) return CommandResult::fail("distance and index are numbers");
    if (sub.spline.points.size() >= kMaxPoints) return CommandResult::fail("a spline holds at most " + std::to_string(kMaxPoints) + " points");
    double width = 0;
    const Got got_width = width_arg(a, "width", width);
    if (got_width == Got::Bad) return CommandResult::fail("width: metres greater than 0");
    sp::SplineSweep sweep;
    const bool has_sweep = read_component(*sub.entity, "SplineSweep", sweep);
    if (got_width == Got::Ok && !has_sweep) return CommandResult::fail("width: the entity has no SplineSweep to give a width to; run spline.sweep first");
    sp::Spline edited = sub.spline;
    std::size_t at = edited.points.size();
    double inserted_at = -1;  // the arc length of a point placed on the curve
    sp::Vec3 position{};
    if (got_position == Got::Ok) {
        position = sp::Vec3{static_cast<float>(xyz[0]), static_cast<float>(xyz[1]), static_cast<float>(xyz[2])};
        if (a.get("index") != nullptr) at = static_cast<std::size_t>(std::clamp(a.num("index"), 0.0, static_cast<double>(edited.points.size())));
    } else {
        // on the curve: the point lands between the neighbours of the segment that holds the distance
        const sp::Curve curve = curve_of(edited);
        if (curve.empty()) return CommandResult::fail("the spline has no length: add points before inserting by distance");
        const double distance = std::clamp(a.num("distance"), 0.0, curve.length());
        std::size_t seg = 0;
        while (seg + 1 < curve.segment_count() && curve.distance_at_segment(seg + 1) <= distance) ++seg;
        at = seg + 1;
        inserted_at = distance;
        const sp::Vec3d p = curve.evaluate(distance).position;
        position = sp::Vec3{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    }
    edited.points.insert(edited.points.begin() + static_cast<std::ptrdiff_t>(at), position);
    Object extra{{"index", whole(at)}, {"position", point_value(position)}};
    const bool widths = has_sweep && (!sweep.widths.empty() || got_width == Got::Ok), rolls = has_sweep && !sweep.rolls.empty();
    sp::SplineCorridor corridor;
    bool listed = false;
    if (read_component(*sub.entity, "SplineCorridor", corridor))
        for (const CorridorList& l : kCorridorLists) {
            PointList& list = corridor.*l.field;
            if (list.empty()) continue;
            listed = true;
            const std::size_t slot = std::min(at, list.size());
            sp::SweepParams values;
            for (const float v : list) values.widths.push_back(static_cast<double>(v));
            // a drop stays with the point before: both halves of a stretch that dropped do
            const double v = l.field == &sp::SplineCorridor::drops ? static_cast<double>(list[slot > 0 ? slot - 1 : 0]) : inserted_value(list, slot, inserted_at >= 0 ? sp::sweep_width_at(curve_of(sub.spline), values, inserted_at) : std::numeric_limits<double>::quiet_NaN());
            list.insert(list.begin() + static_cast<std::ptrdiff_t>(slot), static_cast<float>(v));
        }
    for (const CorridorLayers& l : kCorridorLayers)
        if (NameList& list = corridor.*l.field; !list.empty()) {
            listed = true;
            const std::size_t slot = std::min(at, list.size());
            const schema::StringId before = list[slot > 0 ? slot - 1 : 0];
            list.insert(list.begin() + static_cast<std::ptrdiff_t>(slot), before);
        }
    const sp::SplineCorridor* keep = listed ? &corridor : nullptr;
    water::WaterFall fall;
    bool fall_lists = false;
    if (read_component(*sub.entity, "WaterFall", fall))
        for (const FallList& l : kFallLists)
            if (PointList& list = fall.*l.field; !list.empty()) {
                fall_lists = true;
                const std::size_t slot = std::min(at, list.size());
                sp::SweepParams values;
                for (const float v : list) values.widths.push_back(static_cast<double>(v));
                const double on_curve = inserted_at >= 0 ? sp::sweep_width_at(curve_of(sub.spline), values, inserted_at) : std::numeric_limits<double>::quiet_NaN();
                list.insert(list.begin() + static_cast<std::ptrdiff_t>(slot), static_cast<float>(inserted_value(list, slot, on_curve)));
            }
    const water::WaterFall* keep_fall = fall_lists ? &fall : nullptr;
    if (!widths && !rolls) return store_points(s, sub, edited, std::move(extra), nullptr, Merge::None, keep, keep_fall);
    const sp::SweepParams before = sp::sweep_params(sweep);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    if (widths) {
        // the new point gets the width given, else the one the sweep had there
        if (sweep.widths.empty()) sweep.widths.resize(sub.spline.points.size(), static_cast<float>(sp::profile_span(before)));
        const std::size_t slot = std::min(at, sweep.widths.size());
        if (got_width == Got::Absent) width = inserted_value(sweep.widths, slot, inserted_at >= 0 ? sp::sweep_width_at(curve_of(sub.spline), before, inserted_at) : nan);
        sweep.widths.insert(sweep.widths.begin() + static_cast<std::ptrdiff_t>(slot), static_cast<float>(width));
    }
    if (rolls) {
        const std::size_t slot = std::min(at, sweep.rolls.size());
        const double roll = inserted_value(sweep.rolls, slot, inserted_at >= 0 ? sp::sweep_roll_at(curve_of(sub.spline), before, inserted_at) : nan);
        sweep.rolls.insert(sweep.rolls.begin() + static_cast<std::ptrdiff_t>(slot), static_cast<float>(roll));
    }
    return store_points(s, sub, edited, std::move(extra), &sweep, Merge::None, keep, keep_fall);
}

CommandResult point_move(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    std::vector<std::size_t> indices;
    if (!indices_arg(a, sub.spline.points.size(), indices, error, "the control point to move")) return CommandResult::fail(error);
    double xyz[3], delta[3];
    const Value* positions = a.get("positions");
    const Got got_position = vector_arg(a.get("position"), xyz, 3), got_delta = vector_arg(a.get("delta"), delta, 3);
    if (got_position == Got::Bad || got_delta == Got::Bad) return CommandResult::fail("position and delta: [x, y, z]");
    const bool listed = positions != nullptr && !positions->is_null();
    if (listed && (positions->type() != Type::Array || positions->as_array().size() != indices.size())) return CommandResult::fail("positions: one [x, y, z] per index, in the order of indices");
    if (got_position == Got::Absent && got_delta == Got::Absent && !listed) return CommandResult::fail("pass position [x, y, z] (the entity's space), positions (one per index) or delta [x, y, z]");
    if (got_position == Got::Ok && indices.size() != 1) return CommandResult::fail("position moves one point; pass positions for several");
    // positions pair with indices as given, before they are sorted
    std::vector<std::size_t> order;
    if (listed) {
        const Value* list = a.get("indices");
        if (list == nullptr || list->is_null()) order = indices;
        else for (const Value& v : list->as_array()) order.push_back(static_cast<std::size_t>(v.as_double()));
        if (order.size() != positions->as_array().size()) return CommandResult::fail("positions: one [x, y, z] per index, each index once");
    }
    sp::Spline edited = sub.spline;
    for (std::size_t k = 0; k < (listed ? order.size() : indices.size()); ++k) {
        sp::Vec3& p = edited.points[listed ? order[k] : indices[k]];
        if (listed) {
            if (vector_arg(&positions->as_array()[k], xyz, 3) != Got::Ok) return CommandResult::fail("positions: [[x, y, z], ...] with finite numbers");
            p = sp::Vec3{static_cast<float>(xyz[0]), static_cast<float>(xyz[1]), static_cast<float>(xyz[2])};
        } else if (got_position == Got::Ok) {
            p = sp::Vec3{static_cast<float>(xyz[0]), static_cast<float>(xyz[1]), static_cast<float>(xyz[2])};
        } else {
            p = sp::Vec3{static_cast<float>(static_cast<double>(p.x) + delta[0]), static_cast<float>(static_cast<double>(p.y) + delta[1]), static_cast<float>(static_cast<double>(p.z) + delta[2])};
        }
    }
    Object extra{{"index", whole(indices.front())}, {"indices", index_list(indices)}, {"position", point_value(edited.points[indices.front()])}};
    return store_points(s, sub, edited, std::move(extra), nullptr, merge_arg(a));
}

CommandResult point_remove(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    std::vector<std::size_t> indices;
    if (!indices_arg(a, sub.spline.points.size(), indices, error, "the control point to remove")) return CommandResult::fail(error);
    sp::Spline edited = sub.spline;
    sp::SplineSweep sweep;
    const bool has_sweep = read_component(*sub.entity, "SplineSweep", sweep);
    sp::SplineCorridor corridor;
    const bool has_corridor = read_component(*sub.entity, "SplineCorridor", corridor);
    water::WaterFall fall;
    const bool has_fall = read_component(*sub.entity, "WaterFall", fall);
    bool lists = false, corridor_lists = false, fall_lists = false;
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
        edited.points.erase(edited.points.begin() + static_cast<std::ptrdiff_t>(*it));
        if (has_sweep && *it < sweep.widths.size()) { sweep.widths.erase(sweep.widths.begin() + static_cast<std::ptrdiff_t>(*it)); lists = true; }
        if (has_sweep && *it < sweep.rolls.size()) { sweep.rolls.erase(sweep.rolls.begin() + static_cast<std::ptrdiff_t>(*it)); lists = true; }
        for (const FallList& l : kFallLists)
            if (PointList& list = fall.*l.field; has_fall && *it < list.size()) { list.erase(list.begin() + static_cast<std::ptrdiff_t>(*it)); fall_lists = true; }
        if (!has_corridor) continue;
        for (const CorridorList& l : kCorridorLists)
            if (PointList& list = corridor.*l.field; *it < list.size()) { list.erase(list.begin() + static_cast<std::ptrdiff_t>(*it)); corridor_lists = true; }
        for (const CorridorLayers& l : kCorridorLayers)
            if (NameList& list = corridor.*l.field; *it < list.size()) { list.erase(list.begin() + static_cast<std::ptrdiff_t>(*it)); corridor_lists = true; }
    }
    if (!enough_points(edited, error)) return CommandResult::fail("removing " + std::string(indices.size() == 1 ? "point " + std::to_string(indices.front()) : std::to_string(indices.size()) + " points") + ": " + error);
    Object extra{{"index", whole(indices.front())}, {"indices", index_list(indices)}};
    return store_points(s, sub, edited, std::move(extra), lists ? &sweep : nullptr, Merge::None, corridor_lists ? &corridor : nullptr, fall_lists ? &fall : nullptr);
}

// Sets a per-point list of the sweep (widths or rolls) at the named points: the first value set fills every other point with `fill`.
CommandResult point_list(Session& s, const CommandArgs& a, bool rolls, Adoption* read = nullptr) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    std::vector<std::size_t> indices;
    if (!indices_arg(a, sub.spline.points.size(), indices, error, rolls ? "the control point whose roll to set" : "the control point whose width to set")) return CommandResult::fail(error);
    double value = 0;
    if (rolls) {
        if (a.get("roll") == nullptr || !a.get("roll")->is_number() || !std::isfinite(a.num("roll")) || std::fabs(a.num("roll")) > 180) return CommandResult::fail("roll: degrees from -180 to 180");
        value = a.num("roll");
    } else if (width_arg(a, "width", value) != Got::Ok) {
        return CommandResult::fail("width: metres greater than 0");
    }
    sp::SplineSweep sweep;
    if (!read_component(*sub.entity, "SplineSweep", sweep)) return CommandResult::fail("entity " + sub.id.str() + " has no SplineSweep: run spline.sweep first");
    schema::Buffer<float, sp::kInlinePoints>& list = rolls ? sweep.rolls : sweep.widths;
    const std::size_t n = sub.spline.points.size();
    const float fill = !list.empty() ? list[list.size() - 1] : rolls ? 0.0f : static_cast<float>(sp::profile_span(sp::sweep_params(sweep)));
    if (list.size() > n) list.resize(n);
    while (list.size() < n) list.push_back(fill);
    for (const std::size_t i : indices) list[i] = static_cast<float>(value);
    const std::vector<sp::Validation> issues = sp::validate_sweep(curve_of(sub.spline), sp::sweep_params(sweep));
    if (const std::string why = refusal(issues); !why.empty()) return CommandResult::fail(why);
    Object extra{{"index", whole(indices.front())}, {"indices", index_list(indices)}, {rolls ? "roll" : "width", Value(static_cast<double>(list[indices.front()]))}, {"widths", widths_value(sweep)}, {"rolls", rolls_value(sweep)}};
    const Merge merge = merge_arg(a);
    Adoption none;
    std::vector<scene::Command> batch;
    if (merge == Merge::None) batch.push_back(scene::cmd_set_component(sub.id, "SplineSweep", component_value("SplineSweep", sweep)));
    else batch.push_back(scene::cmd_set_property(sub.id, "SplineSweep", rolls ? "rolls" : "widths", floats_value(list)));
    return commit_read(s, sub.id, std::move(batch), std::move(extra), merge, read != nullptr ? *read : none);
}
CommandResult point_width(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    sp::SplineCorridor corridor;
    Adoption read;
    if (subject_of(s, a, sub, error) && read_component(*sub.entity, "SplineCorridor", corridor) && takes_sweep_width(corridor) && !adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
    return point_list(s, a, false, &read);
}
CommandResult point_roll(Session& s, const CommandArgs& a) { return point_list(s, a, true); }

// Sets a waterfall's numbers at the named points of its river, which gets a WaterFall when it has none.
CommandResult fall_point(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    if (component(*sub.entity, "Water") == nullptr) return CommandResult::fail("entity " + sub.id.str() + " has no Water: run water.add with kind River first");
    std::vector<std::size_t> indices;
    const std::size_t n = sub.spline.points.size();
    if (!indices_arg(a, n, indices, error, "the control point whose fall to set")) return CommandResult::fail(error);
    water::WaterFall fall;
    const bool had = read_component(*sub.entity, "WaterFall", fall);
    Object lists;
    for (const FallList& l : kFallLists) {
        const Value* v = a.get(l.one);
        if (v == nullptr || v->is_null()) continue;
        const double most = l.field == &water::WaterFall::water ? 4 : 1;
        if (!v->is_number() || !(v->as_double() >= 0) || v->as_double() > most) return CommandResult::fail(std::string(l.one) + " is a number from 0 to " + std::to_string(static_cast<int>(most)));
        PointList& list = fall.*l.field;
        if (list.size() > n) list.resize(n);
        const float fill = list.empty() ? l.everywhere : list[list.size() - 1];
        while (list.size() < n) list.push_back(fill);
        for (const std::size_t i : indices) list[i] = static_cast<float>(v->as_double());
        lists.emplace_back(l.list, floats_value(list));
    }
    if (lists.empty()) return CommandResult::fail("pass water, strands or both");
    Object extra{{"index", whole(indices.front())}, {"indices", index_list(indices)}};
    for (const auto& [key, value] : lists) extra.emplace_back(key, value);
    const Merge merge = merge_arg(a);
    std::vector<scene::Command> batch;
    if (merge == Merge::None || !had) batch.push_back(scene::cmd_set_component(sub.id, "WaterFall", component_value("WaterFall", fall)));
    else for (const auto& [key, value] : lists) batch.push_back(scene::cmd_set_property(sub.id, "WaterFall", key, value));
    Adoption none;
    return commit_read(s, sub.id, std::move(batch), std::move(extra), merge, none);
}

// ---- spline.sweep ------------------------------------------------------------------------------------------------------------

CommandResult spline_sweep(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    sp::SplineSweep sweep;
    (void)read_component(*sub.entity, "SplineSweep", sweep);
    static constexpr const char* kNumbers[] = {"step", "u_scale", "v_scale", "start", "end", "crease_angle", "layers"};
    for (const char* key : kNumbers) if (!finite_arg(a, key)) return CommandResult::fail(std::string(key) + " is a number");
    const std::string preset = a.str("preset");
    if (!preset.empty() && a.get("profile") != nullptr) return CommandResult::fail("pass preset or profile, not both");
    if (!preset.empty()) {
        std::vector<sp::Vec2> points;
        bool closed = false;
        if (!sp::profile_preset(preset, points, closed)) return CommandResult::fail("preset: road, river, pipe or rail, not '" + preset + "'");
        sweep.profile.assign(points.begin(), points.end());
        sweep.profile_closed = closed;
    }
    if (const Value* profile = a.get("profile"); profile != nullptr && !profile->is_null()) {
        if (profile->type() != Type::Array || profile->as_array().size() > kMaxPoints) return CommandResult::fail("profile: [[x, y], ...] in the frame's right and up plane");
        sweep.profile.clear();
        for (const Value& p : profile->as_array()) {
            double xy[2];
            if (vector_arg(&p, xy, 2) != Got::Ok) return CommandResult::fail("profile: each point is [x, y] with finite numbers");
            sweep.profile.push_back(sp::Vec2{static_cast<float>(xy[0]), static_cast<float>(xy[1])});
        }
        sweep.profile_closed = false;
    }
    if (a.get("profile_closed") != nullptr) sweep.profile_closed = a.flag("profile_closed");
    auto number = [&](const char* key, float& field) { if (a.get(key) != nullptr) field = static_cast<float>(a.num(key)); };
    number("step", sweep.step);
    number("u_scale", sweep.u_scale);
    number("v_scale", sweep.v_scale);
    number("start", sweep.start);
    number("end", sweep.end);
    number("crease_angle", sweep.crease_angle);
    if (a.get("layers") != nullptr) sweep.layers = static_cast<std::uint32_t>(std::clamp(a.num("layers"), 0.0, 4294967295.0));
    if (a.get("cast_shadows") != nullptr) sweep.cast_shadows = a.flag("cast_shadows");
    if (a.get("caps") != nullptr) sweep.caps = a.flag("caps");
    if (const Value* w = a.get("widths"); w != nullptr && !w->is_null()) {
        if (w->type() != Type::Array || w->as_array().size() > kMaxPoints) return CommandResult::fail("widths: metres per control point, [w0, w1, ...]; [] clears them");
        sweep.widths.clear();
        for (const Value& v : w->as_array()) {
            if (!v.is_number() || !std::isfinite(v.as_double())) return CommandResult::fail("widths: metres per control point, [w0, w1, ...]");
            sweep.widths.push_back(static_cast<float>(v.as_double()));
        }
    }
    if (const Value* w = a.get("rolls"); w != nullptr && !w->is_null()) {
        if (w->type() != Type::Array || w->as_array().size() > kMaxPoints) return CommandResult::fail("rolls: degrees per control point, [r0, r1, ...]; [] clears them");
        sweep.rolls.clear();
        for (const Value& v : w->as_array()) {
            if (!v.is_number() || !std::isfinite(v.as_double())) return CommandResult::fail("rolls: degrees per control point, [r0, r1, ...]");
            sweep.rolls.push_back(static_cast<float>(v.as_double()));
        }
    }
    if (a.get("colliders") != nullptr) {
        const std::string c = lower(a.str("colliders"));
        if (c != "none" && c != "static") return CommandResult::fail("colliders: None or Static, not '" + a.str("colliders") + "'");
        sweep.colliders = c == "static" ? sp::SweepColliders::Static : sp::SweepColliders::None;
    }
    std::uint64_t material = 0;
    const Got got_material = asset_arg(s, a.get("material"), {}, {}, material, error);
    if (got_material == Got::Bad) return CommandResult::fail("material: " + error);
    if (got_material == Got::Ok) sweep.material.id = material;
    if (!(sweep.u_scale > 0) || !(sweep.v_scale > 0)) return CommandResult::fail("u_scale and v_scale are metres per UV unit and must be greater than 0");
    if (sweep.start < 0 || sweep.end < 0) return CommandResult::fail("start and end are arc lengths in metres, 0 or more");
    const std::vector<sp::Validation> issues = sp::validate_sweep(curve_of(sub.spline), sp::sweep_params(sweep));
    if (const std::string why = refusal(issues); !why.empty()) return CommandResult::fail(why);
    std::vector<scene::Command> batch{scene::cmd_set_component(sub.id, "SplineSweep", component_value("SplineSweep", sweep))};
    add_transform(s, batch, *sub.entity, sub.id);
    // a Static sweep is the shape of a Mesh collider: the entity gets one when it has none
    bool collider_added = false;
    if (sweep.colliders == sp::SweepColliders::Static && !entity_has(s, *sub.entity, "Collider")) {
        batch.push_back(scene::cmd_set_component(sub.id, "Collider", Value(Object{{"shape", Value("Mesh")}})));
        collider_added = true;
    }
    const sp::SweepMesh mesh = sp::sweep_mesh(curve_of(sub.spline), sp::sweep_params(sweep));
    return commit(s, sub.id, std::move(batch), Object{{"rings", whole(mesh.ring_count)}, {"vertices", whole(mesh.positions.size())}, {"triangles", whole(mesh.indices.size() / 3)}, {"hash", Value(hex16(mesh.hash()))}, {"collider_added", Value(collider_added)}});
}

// ---- spline.array ------------------------------------------------------------------------------------------------------------

// The modules a prefab array spawned: children that are prefab instances named "Module <n>".
bool is_module(const scene::Entity& e) { return e.prefab != nullptr && e.name.starts_with("Module ") && e.name.size() > 7 && std::all_of(e.name.begin() + 7, e.name.end(), [](char c) { return c >= '0' && c <= '9'; }); }

std::string prefab_path_of(std::string text) {
    while (text.starts_with("/")) text.erase(0, 1);
    if (!text.starts_with("prefabs/")) text = "prefabs/" + text;
    return text;
}

CommandResult spline_array(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    scene::Document& d = *s.active()->doc;
    sp::SplineArray array;
    (void)read_component(*sub.entity, "SplineArray", array);
    static constexpr const char* kNumbers[] = {"interval", "count", "start", "end", "min_spacing", "max_spacing", "layers"};
    for (const char* key : kNumbers) if (!finite_arg(a, key)) return CommandResult::fail(std::string(key) + " is a number");
    if (a.get("placement") != nullptr) {
        const std::string p = lower(a.str("placement"));
        if (p == "interval") array.placement = sp::ArrayPlacement::Interval;
        else if (p == "count") array.placement = sp::ArrayPlacement::Count;
        else if (p == "positions") array.placement = sp::ArrayPlacement::Positions;
        else return CommandResult::fail("placement: Interval, Count or Positions, not '" + a.str("placement") + "'");
    }
    if (a.get("anchor") != nullptr) {
        const std::string p = lower(a.str("anchor"));
        if (p == "between") array.anchor = sp::CountAnchor::Between;
        else if (p == "inclusive") array.anchor = sp::CountAnchor::Inclusive;
        else if (p == "start") array.anchor = sp::CountAnchor::Start;
        else return CommandResult::fail("anchor: Between, Inclusive or Start, not '" + a.str("anchor") + "'");
    }
    if (a.get("align") != nullptr) {
        const std::string p = lower(a.str("align"));
        if (p == "frame") array.align = sp::ArrayAlign::Frame;
        else if (p == "upright") array.align = sp::ArrayAlign::Upright;
        else return CommandResult::fail("align: Frame or Upright, not '" + a.str("align") + "'");
    }
    auto number = [&](const char* key, float& field) { if (a.get(key) != nullptr) field = static_cast<float>(a.num(key)); };
    number("interval", array.interval);
    number("start", array.start);
    number("end", array.end);
    number("min_spacing", array.min_spacing);
    number("max_spacing", array.max_spacing);
    if (a.get("count") != nullptr) array.count = static_cast<std::uint32_t>(std::clamp(a.num("count"), 0.0, 4294967295.0));
    if (a.get("layers") != nullptr) array.layers = static_cast<std::uint32_t>(std::clamp(a.num("layers"), 0.0, 4294967295.0));
    if (a.get("cast_shadows") != nullptr) array.cast_shadows = a.flag("cast_shadows");
    if (const Value* p = a.get("positions"); p != nullptr && !p->is_null()) {
        if (p->type() != Type::Array || p->as_array().size() > kMaxPoints) return CommandResult::fail("positions: arc lengths in metres, [d0, d1, ...]");
        array.positions.clear();
        for (const Value& v : p->as_array()) {
            if (!v.is_number() || !std::isfinite(v.as_double())) return CommandResult::fail("positions: arc lengths in metres, [d0, d1, ...]");
            array.positions.push_back(static_cast<float>(v.as_double()));
        }
        if (a.get("placement") == nullptr) array.placement = sp::ArrayPlacement::Positions;
    }
    double offset[3];
    const Got got_offset = vector_arg(a.get("offset"), offset, 3);
    if (got_offset == Got::Bad) return CommandResult::fail("offset: [x, y, z] in frame space (x right, y up, z along)");
    if (got_offset == Got::Ok) array.offset = sp::Vec3{static_cast<float>(offset[0]), static_cast<float>(offset[1]), static_cast<float>(offset[2])};
    std::uint64_t asset = 0;
    const Got got_mesh = asset_arg(s, a.get("mesh"), "mesh:", a.str("mesh_name"), asset, error);
    if (got_mesh == Got::Bad) return CommandResult::fail("mesh: " + error);
    if (got_mesh == Got::Ok) array.mesh.id = asset;
    const Got got_material = asset_arg(s, a.get("material"), {}, {}, asset, error);
    if (got_material == Got::Bad) return CommandResult::fail("material: " + error);
    if (got_material == Got::Ok) array.material.id = asset;
    std::string prefab;
    if (a.get("prefab") != nullptr) {
        if (!stays_below(a.str("prefab"))) return CommandResult::fail("prefab: a prefab of the project (prefabs/<name>), without ..");
        prefab = a.str("prefab").empty() ? std::string() : prefab_path_of(a.str("prefab"));
        array.prefab = prefab.empty() ? schema::StringId{} : schema::intern(prefab);
    } else {
        prefab = std::string(schema::intern_text(array.prefab));
    }
    if (!prefab.empty()) {
        const std::string name = prefab.substr(std::string_view("prefabs/").size());
        const auto& docs = s.project()->documents();
        const bool found = std::any_of(docs.begin(), docs.end(), [&](const scene::DocumentEntry& e) { return e.kind == "prefab" && (e.name == name || e.path == prefab); });
        if (!found) return CommandResult::fail("prefab: no prefab " + prefab + " in the project");
    }
    sp::ArrayParams params = sp::array_params(array);
    const sp::Curve curve = curve_of(sub.spline);
    const std::vector<sp::Validation> issues = sp::validate_array(curve, params);
    if (const std::string why = refusal(issues); !why.empty()) return CommandResult::fail(why);
    std::vector<scene::Command> batch{scene::cmd_set_component(sub.id, "SplineArray", component_value("SplineArray", array))};
    add_transform(s, batch, *sub.entity, sub.id);
    // modules that are entities: the earlier ones go, the new ones come from the placements as instances of the prefab
    std::uint64_t removed = 0, spawned = 0;
    for (const scene::LocalId child : sub.entity->children) {
        const scene::Entity* ce = d.find(child);
        if (ce != nullptr && is_module(*ce)) { batch.push_back(scene::cmd_destroy(child)); ++removed; }
    }
    const std::vector<sp::Placement> placements = sp::array_placements(curve, params);
    if (!prefab.empty()) {
        scene::LocalId id;
        for (const sp::Placement& pl : placements) {
            id = id.valid() ? d.free_id(id) : d.next_id();
            scene::Transform t;
            t.position = pl.position;
            t.rotation = pl.rotation;
            std::uint64_t stable = core::hash_combine(sub.entity->stable, std::uint64_t{pl.index} + 1);
            if (stable == 0) stable = 1;
            Object instance{{"id", Value(id.str())}, {"stable", Value(hex16(stable))}, {"name", Value("Module " + std::to_string(pl.index))},
                            {"prefab", Value(Object{{"path", Value(prefab)}})}, {"components", Value(Object{{"Transform", component_value("Transform", t)}})}};
            scene::Command create = scene::cmd_create("Module " + std::to_string(pl.index), sub.id, 0xFFFFFFFFu, id);
            create.stable = stable;
            create.payload = Value(std::move(instance));
            batch.push_back(std::move(create));
            ++spawned;
        }
    }
    return commit(s, sub.id, std::move(batch), Object{{"placements", whole(placements.size())}, {"modules_spawned", whole(spawned)}, {"modules_removed", whole(removed)}, {"warnings", validations_value(warnings_of(issues))}});
}

// ---- spline.corridor.apply ---------------------------------------------------------------------------------------------------

// The files a corridor wrote: undo puts the bytes back (or removes a file that was new), redo writes the edited ones again.
// The height maps one corridor shapes: read, computed and encoded on any thread.
struct HeightFiles {
    struct One {
        std::string path, file, after;
        core::ContentHash read_as;
        double origin_x = 0, origin_z = 0, spacing = 1, height_scale = 256, height_offset = 0;
        std::uint64_t changed = 0;
        sp::GridRect dirty;
    };
    std::vector<One> files;
    std::unique_ptr<sp::Curve> curve;
    sp::SplineCorridor corridor;
    std::optional<sp::SplineSweep> sweep;
    std::uint64_t changed = 0;
    std::string error;

    void run() {
        std::vector<sp::HeightGrid> grids;
        for (One& f : files) {
            std::vector<std::uint8_t> bytes;
            (void)platform::read_file(f.file, bytes);
            f.read_as = core::content_hash(std::span<const std::uint8_t>(bytes));
            sp::HeightGrid g;
            if (!sp::read_height_png(f.file, g, error)) { error = "heightmaps: " + error; return; }
            g.origin_x = f.origin_x;
            g.origin_z = f.origin_z;
            g.spacing = f.spacing;
            g.height_scale = f.height_scale;
            g.height_offset = f.height_offset;
            grids.push_back(std::move(g));
        }
        const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(*curve, corridor, sweep ? &*sweep : nullptr);
        if (const std::vector<sp::Validation> issues = sp::validate_corridor(centre, grids, corridor); !issues.empty()) { error = refusal(issues); return; }
        const sp::CorridorEdit edit = sp::apply_corridor(grids, centre, corridor);
        changed = edit.changed;
        for (std::size_t i = 0; i < files.size(); ++i) {
            for (std::size_t k = 0; k < grids[i].size(); ++k) if (grids[i].u16[k] != edit.grids[i].u16[k]) ++files[i].changed;
            files[i].dirty = edit.dirty[i];
            if (files[i].changed == 0) continue;
            const std::vector<std::uint8_t> png = sp::encode_height_png(edit.grids[i]);
            files[i].after.assign(png.begin(), png.end());
        }
    }
    [[nodiscard]] Array answer() const {
        Array out;
        for (const One& f : files) {
            Object o{{"path", Value(f.path)}, {"changed", whole(f.changed)}};
            const auto at = [](auto v) { return whole(static_cast<std::uint64_t>(std::max(0, v))); };
            if (const sp::GridRect& r = f.dirty; !r.empty()) o.emplace_back("dirty", Value(Array{at(r.x0), at(r.z0), at(r.x1), at(r.z1)}));
            out.emplace_back(Value(std::move(o)));
        }
        return out;
    }
};
// What a corridor's shape follows from of its object: another text means the files were made for an older one.
std::string corridor_basis(Session& s, const scene::Entity& e, scene::LocalId id) {
    std::string out;
    for (const auto& [type, value] : e.components) if (type.starts_with("Spline")) out += type + core::json::write_line(value);
    const scene::Mat4 at = prefab_world_matrix(s, *s.active()->doc, id);
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) out += " " + std::to_string(at.at(r, c));
    return out;
}

sp::Vec3d world_point(const scene::Mat4& m, const sp::Vec3& p) {
    auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * static_cast<double>(p.x) + static_cast<double>(m.at(r, 1)) * static_cast<double>(p.y) + static_cast<double>(m.at(r, 2)) * static_cast<double>(p.z) + static_cast<double>(m.at(r, 3)); };
    return sp::Vec3d{row(0), row(1), row(2)};
}

// A corridor that holds ground, as the last edit left it: what an edit changed is read against it.
struct HeldCorridor {
    std::uint64_t stable = 0;
    scene::LocalId id;
    std::string spline_text, corridor_text, sweep_text;
    scene::Mat4 matrix;
    sp::Spline spline;
    sp::SplineCorridor corridor;
    std::optional<sp::SplineSweep> sweep;
    std::string mouth_text;
    std::string document;  // that holds it, by read_held_now
    bool gone = false;     // deleted, or its ground given back: those commands did it, and an undo looks again
    [[nodiscard]] sp::Curve curve() const {
        std::vector<sp::Vec3d> points;
        for (const sp::Vec3& p : spline.points) points.push_back(world_point(matrix, p));
        return sp::Curve::build(points, spline.closed, static_cast<double>(spline.tension), spline.samples_per_segment);
    }
    [[nodiscard]] bool takes_the_sweeps_width() const { return takes_sweep_width(corridor); }
};
struct FollowState final : CommandState {
    std::string directory;                  // the world's
    std::vector<const void*> documents;     // open at the last look
    std::vector<HeldCorridor> held;
    std::vector<std::uint64_t> mouths;      // rivers that end in another water: of every document of a streamed world, else of the active one
    std::size_t entities = 0;               // in the open documents at that look
    std::unordered_map<std::uint64_t, std::pair<std::string, scene::LocalId>> places;  // where find_stable saw them last
    std::unordered_set<std::uint64_t> nowhere;  // what it looked for in vain while these documents held so many entities
    std::vector<std::pair<const void*, std::size_t>> searched;
    bool looked = false, running = false;
    bool live = false;                      // a pointer drag has moved a corridor
    Session::EditMark began;                // the undo history before the edit or the drag that is followed
    std::shared_ptr<const sp::CorridorGround> ground;
    std::uint32_t touched[4] = {~0u, ~0u, 0, 0};
    double ms = -1;
    bool carving = false;                   // the released drag's ground is being built on a job
    std::size_t next = 0;                   // the corridor to look at when it is done
    std::int64_t began_ns = 0;
};
FollowState& follow_state(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.corridor_follow");
    if (st == nullptr) st = std::make_unique<FollowState>();
    return static_cast<FollowState&>(*st);
}
bool read_held(Session& s, const scene::Document& doc, scene::LocalId id, HeldCorridor& out) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const Value *spline = component(*e, "Spline"), *corridor = component(*e, "SplineCorridor"), *sweep = component(*e, "SplineSweep");
    if (spline == nullptr || corridor == nullptr || !read_component(*e, "Spline", out.spline) || !read_component(*e, "SplineCorridor", out.corridor) || out.corridor.world == sp::SplineCorridor{}.world) return false;
    out.stable = e->stable;
    out.id = id;
    out.spline_text = core::json::write(*spline);
    out.corridor_text = core::json::write(*corridor);
    out.sweep_text = sweep != nullptr ? core::json::write(*sweep) : std::string();
    out.sweep = sweep_of(*e);
    out.matrix = prefab_world_matrix(s, doc, id);
    const Value* mouth = component(*e, "SplineMouth");
    const Value* target = mouth != nullptr ? mouth->find("target") : nullptr;
    out.mouth_text = target != nullptr ? core::json::write(*target) : std::string();
    return true;
}

// ---- mouths and joins (manual 36, "Mouths and joins") ----

struct Found { const scene::Document* doc = nullptr; const scene::Entity* entity = nullptr; };
Found find_stable(Session& s, std::uint64_t stable) {
    FollowState& st = follow_state(s);
    auto& places = st.places;
    if (const auto at = places.find(stable); at != places.end())
        if (const OpenDocument* d = s.document(at->second.first); d != nullptr)
            if (const scene::Entity* e = d->doc->find(at->second.second); e != nullptr && e->stable == stable) return {d->doc.get(), e};
    std::vector<std::pair<const void*, std::size_t>> open;
    for (const auto& d : s.documents()) open.emplace_back(d->doc.get(), d->doc->entity_count());
    if (open != st.searched) { st.nowhere.clear(); st.searched = std::move(open); }
    if (st.nowhere.contains(stable)) return {};
    for (const auto& d : s.documents())
        for (const scene::LocalId e : d->doc->all())
            if (const scene::Entity* found = d->doc->find(e); found->stable == stable) { places[stable] = {d->name, e}; return {d->doc.get(), found}; }
    st.nowhere.insert(stable);
    return {};
}
std::string name_of(Session& s, const scene::Document* doc) {
    for (const auto& d : s.documents()) if (d->doc.get() == doc) return d->name;
    return {};
}
Found receiver_of(Session& s, const scene::Document& doc, const sp::SplineMouth& mouth) {
    if (mouth.target.id == 0) return {};
    if (mouth.target.id >= (std::uint64_t{1} << 30)) return find_stable(s, mouth.target.id);
    return {&doc, doc.find(scene::LocalId{static_cast<std::uint32_t>(mouth.target.id)})};
}
sp::Curve world_curve(const scene::Mat4& m, const sp::Spline& spline) {
    std::vector<sp::Vec3d> points;
    for (const sp::Vec3& p : spline.points) points.push_back(world_point(m, p));
    return sp::Curve::build(points, spline.closed, static_cast<double>(spline.tension), spline.samples_per_segment);
}
double end_width(const sp::Curve& river, const std::optional<sp::SplineSweep>& sweep, const sp::SplineCorridor& corridor) {
    if (!sweep.has_value()) return sp::corridor_section_at(river, corridor, nullptr, river.points().empty() ? 0 : river.points().size() - 1).width;
    return sweep->widths.empty() ? sp::profile_span(sp::sweep_params(*sweep)) : sp::sweep_width_at(river, *sweep, river.length());
}
constexpr int kMouthsInARow = 8;
bool end_at_mouth(Session& s, const scene::Document& doc, const scene::Entity& e, const scene::Mat4& m, sp::Spline& spline, sp::SplineMouth& mouth, std::string& error, int depth = 0);
// The river's end in the water of `into`: a river, a lake or the sea, by its components. A river that ends in another one itself ends there first.
bool solve_mouth(Session& s, const Found& into, const sp::Curve& river, double width, sp::SplineMouth& mouth, std::string& error, int depth = 0) {
    if (into.entity == nullptr) { error = "the water the river ends in is in no open document"; return false; }
    const scene::Entity& e = *into.entity;
    const scene::Mat4 m = prefab_world_matrix(s, *into.doc, e.id);
    sp::MouthEnd end;
    water::Water body;
    sp::Spline spline;
    if (component(e, "Ocean") != nullptr) {
        mouth.kind = sp::MouthKind::Sea;
        if (!sp::sea_mouth(river, width, world_point(m, {}).y, end, error)) return false;
    } else if (const std::optional<sp::SplineSweep> sweep = sweep_of(e); sweep.has_value() && read_component(e, "Spline", spline)) {
        mouth.kind = sp::MouthKind::River;
        sp::SplineMouth onward;
        std::string ignored;
        if (depth < kMouthsInARow) (void)end_at_mouth(s, *into.doc, e, m, spline, onward, ignored, depth + 1);
        if (!sp::river_mouth(river, width, world_curve(m, spline), *sweep, end, error)) return false;
    } else if (read_component(e, "Water", body) && body.kind == water::WaterKind::Lake) {
        mouth.kind = sp::MouthKind::Lake;
        const float x = body.size.x / 2, y = body.size.y / 2, z = body.size.z / 2;
        const sp::Vec3d sheet[4] = {world_point(m, {-x, y, -z}), world_point(m, {x, y, -z}), world_point(m, {x, y, z}), world_point(m, {-x, y, z})};
        water::LakeOutline outline;
        if (read_component(e, "LakeOutline", outline)) {
            const auto shape = water::lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])});
            if (!shape.error.empty()) { error = shape.error; return false; }
            const auto top = [&](schema::Vec2 p) { return world_point(m, {p.x, y, p.y}); };
            std::vector<sp::LakeEdge> edges;
            for (const auto& edge : shape.edges) edges.push_back({top(edge.a), top(edge.b)});
            if (!sp::lake_mouth(river, width, edges, end, error)) return false;
        } else if (!sp::lake_mouth(river, width, sheet, end, error)) return false;
    } else { error = "'" + e.name + "' is no water a river can end in: a spline with a SplineSweep, a lake or an ocean"; return false; }
    mouth.level = end.level; mouth.end = end.end; mouth.left = end.left; mouth.right = end.right; mouth.downstream = end.downstream;
    mouth.edge_left = end.edge_left; mouth.edge_right = end.edge_right;
    return true;
}
sp::Vec3 local_point(const scene::Mat4& m, const sp::Vec3d& p) {
    const scene::Mat4 back = m.inverse();
    const sp::Vec3d q = world_point(back, {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
    return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)};
}
// The end of a river that has a mouth, put where its water is now; as it is when it has none or the water is not open.
bool end_at_mouth(Session& s, const scene::Document& doc, const scene::Entity& e, const scene::Mat4& m, sp::Spline& spline, sp::SplineMouth& mouth, std::string& error, int depth) {
    if (!read_component(e, "SplineMouth", mouth) || spline.points.empty()) return false;
    sp::SplineCorridor corridor;
    (void)read_component(e, "SplineCorridor", corridor);
    const sp::Curve river = world_curve(m, spline);
    if (!solve_mouth(s, receiver_of(s, doc, mouth), river, end_width(river, sweep_of(e), corridor), mouth, error, depth)) return false;
    const sp::Vec3 at = local_point(m, mouth.end);
    sp::Vec3& last = spline.points[spline.points.size() - 1];
    // a millimetre is rounding, not a move
    if (std::fabs(at.x - last.x) + std::fabs(at.y - last.y) + std::fabs(at.z - last.z) > 1e-3f) last = at;
    return true;
}
void end_at_mouth(Session& s, HeldCorridor& c) {
    if (c.mouth_text.empty()) return;
    const Found river = find_stable(s, c.stable);
    sp::SplineMouth mouth;
    std::string ignored;
    if (river.entity == nullptr || c.spline.points.empty()) return;
    const sp::Vec3 last = c.spline.points[c.spline.points.size() - 1];
    if (!end_at_mouth(s, *river.doc, *river.entity, c.matrix, c.spline, mouth, ignored)) return;
    if (const sp::Vec3 now = c.spline.points[c.spline.points.size() - 1]; now.x != last.x || now.y != last.y || now.z != last.z) c.spline_text = core::json::write(points_value(c.spline));
}
void join_run(Session& s, const Found& river, sp::CorridorRun& run) {
    run.stable = river.entity->stable;
    sp::SplineMouth mouth;
    run.mouth = read_component(*river.entity, "SplineMouth", mouth);
    if (!run.mouth) return;
    const Found into = receiver_of(s, *river.doc, mouth);
    run.receiver = into.entity != nullptr ? into.entity->stable : 0;
}
// The corridor as the open documents hold it now; an edit may have moved it into another one, under another id.
bool read_held_now(Session& s, const HeldCorridor& was, HeldCorridor& now) {
    const Found at = find_stable(s, was.stable);
    if (at.entity == nullptr || !read_held(s, *at.doc, at.entity->id, now)) return false;
    now.document = name_of(s, at.doc);
    return true;
}
// ---- the ground under the world's corridors (manual 36, "Corridor ground") ----

bool load_ground(const TerrainSubject& at, terrain::FileDiff& file, sp::CorridorGround& ground, std::string& error) {
    file = terrain::FileDiff{};
    file.path = platform::join(at.directory, "corridors.base");
    // a write that is still behind the frame counts as on the disk
    const terrain::TileRead state = terrain::read_tile_file_state(file.path, file.before);
    file.had_file = state == terrain::TileRead::Present;
    if (state == terrain::TileRead::Error) { error = "cannot read " + file.path; return false; }
    if (!sp::decode_corridor_ground(file.before, ground, error)) { error = file.path + ": " + error; return false; }
    return true;
}
// The ground file joins the terrain edit's step when it changed: written with the tiles, put back by their undo.
void finish_ground(const sp::CorridorGround& ground, terrain::FileDiff file, terrain::StrokeEdit& edit) {
    file.after = sp::encode_corridor_ground(ground);
    file.has_file = !file.after.empty();
    if (file.had_file != file.has_file || file.before != file.after) edit.files.push_back(std::move(file));
}
void unite(std::uint32_t r[4], const std::uint32_t o[4]) { r[0] = std::min(r[0], o[0]); r[1] = std::min(r[1], o[1]); r[2] = std::max(r[2], o[2]); r[3] = std::max(r[3], o[3]); }
bool overlaps(const std::uint32_t a[4], const std::uint32_t b[4]) { return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3]; }
// World metres x0 z0 x1 z1 as the global samples around them.
void sample_rect(const TerrainSubject& at, const double box[4], std::uint32_t r[4]) {
    const scene::WorldGrid& g = at.doc().grid();
    const std::uint32_t samples = at.doc().terrain().samples;
    const double spacing = static_cast<double>(static_cast<float>(g.cell) / static_cast<float>(samples - 1));
    const double wide = static_cast<double>(g.count_x * (samples - 1)), deep = static_cast<double>(g.count_z * (samples - 1));
    r[0] = static_cast<std::uint32_t>(std::clamp(std::floor((box[0] - g.origin_x) / spacing), 0.0, wide));
    r[1] = static_cast<std::uint32_t>(std::clamp(std::floor((box[1] - g.origin_z) / spacing), 0.0, deep));
    r[2] = static_cast<std::uint32_t>(std::clamp(std::ceil((box[2] - g.origin_x) / spacing), 0.0, wide));
    r[3] = static_cast<std::uint32_t>(std::clamp(std::ceil((box[3] - g.origin_z) / spacing), 0.0, deep));
}
// A corridor of the ground as `before` or the open documents hold it, its curve in the world; one whose entity is in no open document refuses.
bool run_of(Session& s, std::uint64_t stable, std::vector<std::unique_ptr<sp::Curve>>& curves, std::vector<sp::CorridorRun>& runs, std::string& error, const std::vector<HeldCorridor>* before = nullptr) {
    if (before != nullptr)
        if (const auto was = std::find_if(before->begin(), before->end(), [&](const HeldCorridor& h) { return h.stable == stable; }); was != before->end()) {
            curves.push_back(std::make_unique<sp::Curve>(was->curve()));
            runs.push_back({curves.back().get(), was->corridor, was->sweep});
            if (const Found river = find_stable(s, stable); river.entity != nullptr) join_run(s, river, runs.back());
            return true;
        }
    const auto [holder, e] = find_stable(s, stable);
    sp::Spline spline;
    sp::SplineCorridor corridor;
    if (e == nullptr || !read_component(*e, "Spline", spline) || !read_component(*e, "SplineCorridor", corridor)) {
        error = "the corridor " + hex16(stable) + " shares this ground and is in no open document: open the document that holds it, or give its ground back with spline.corridor.restore lost=" + hex16(stable) + " if the river is gone for good";
        return false;
    }
    const scene::Mat4 m = prefab_world_matrix(s, *holder, e->id);
    sp::SplineMouth mouth;
    std::string ignored;
    (void)end_at_mouth(s, *holder, *e, m, spline, mouth, ignored);
    curves.push_back(std::make_unique<sp::Curve>(world_curve(m, spline)));
    runs.push_back({curves.back().get(), corridor, sweep_of(*e)});
    join_run(s, {holder, e}, runs.back());
    return true;
}
// The corridors of the ground whose samples reach `r`, in the order of their first application; `self` stands for the corridor being applied.
bool runs_for(Session& s, const sp::CorridorGround& ground, const std::uint32_t r[4], std::uint64_t self, const sp::CorridorRun* self_run,
              std::vector<std::unique_ptr<sp::Curve>>& curves, std::vector<sp::CorridorRun>& runs, std::size_t& self_at, std::string& error) {
    for (const sp::CorridorGround::Corridor& c : ground.corridors) {
        if (!overlaps(c.rect, r)) continue;
        if (c.stable != self) { if (!run_of(s, c.stable, curves, runs, error)) return false; continue; }
        if (self_run == nullptr) continue;
        self_at = runs.size();
        runs.push_back(*self_run);
        if (const Found me = find_stable(s, self); me.entity != nullptr) join_run(s, me, runs.back());
    }
    return true;
}

// The version 1 corridors that reach `r`, or each other from there, take their layer heights as they stood before the edit. The other corridors
// of the world are not asked for. What the corridor `lost`, gone with its document, left in the ground counts as strokes.
bool adopt_ground(Session& s, const TerrainSubject& at, const std::uint32_t r[4], sp::CorridorGround& ground, bool& adopted, sp::OlderStrokes& strokes, std::string& error, std::uint64_t lost = 0) {
    strokes = {};
    const std::vector<std::size_t> group = sp::unadopted_corridors(ground, r);
    adopted = !group.empty();
    if (group.empty()) return true;
    std::vector<std::unique_ptr<sp::Curve>> curves;
    std::vector<sp::CorridorRun> runs;
    for (const std::size_t i : group)
        if (const std::uint64_t stable = ground.corridors[i].stable; stable != lost && !run_of(s, stable, curves, runs, error, &follow_state(s).held)) return false;
    return sp::adopt_corridor_ground(at.directory, at.doc().terrain(), at.doc().grid(), group, runs, ground, strokes, error, at.root.get());
}
std::string samples_text(std::uint64_t n) { return n == 1 ? "1 sample" : std::to_string(n) + " samples"; }
std::string strokes_question(std::uint64_t strokes, const char* command) {
    return "this ground was made by an older editor, and " + samples_text(strokes) + " in its bands hold more than the corridors give: brush strokes made there, or a corridor changed since it was applied. " + command +
           " strokes=keep leaves what stands on the old bed on top, strokes=drop takes it away; where the corridors had changed nothing the ground stays below them and comes back with a delete";
}
// `strokes`: those that stay on top.
void say_adopted(Session& s, const TerrainSubject& at, std::uint64_t strokes, std::uint64_t beside = 0) {
    std::string text = "corridors of " + at.world->name + " were made by an older editor: their ground is now a layer of its own";
    if (strokes > 0) text += ". " + samples_text(strokes) + " in their bands hold more than the corridors give; they are kept as strokes on top. If that is an old bed and no brush stroke, spline.corridor.apply terrain=true strokes=drop takes it away";
    if (beside > 0) text += ". " + samples_text(beside) + " differ where the corridors had changed nothing: that ground lies below them now and comes back when they go";
    s.log(strokes + beside > 0 ? core::Severity::Warning : core::Severity::Info, "editor", text);
}
// The plants of the beds in the samples `r`, in the ground and in the chunks' cells; a world without a vegetation table has none.
bool plants_step(const std::string& directory, const scene::WorldTerrain& block, const scene::WorldGrid& g, const platform::ResolvedRoot* root, sp::CorridorGround& ground, const std::uint32_t r[4], const sp::BedPlants& beds,
                 terrain::StrokeEdit& edit, std::string& error) {
    if (beds.bare.empty() && ground.plants.empty()) return true;
    const std::uint32_t q = block.samples - 1, x1 = std::min(r[2], g.count_x * q), z1 = std::min(r[3], g.count_z * q);
    if (x1 <= r[0] || z1 <= r[1]) return true;
    const std::uint32_t quads[4] = {r[0], r[1], x1 - 1, z1 - 1};
    PlantCells cells;
    if (!cells.read(directory, block, g, quads, error, root)) return false;
    if (sp::clear_corridor_plants(ground, quads, beds.bare, cells.words, beds.drop)) cells.add_to(edit);
    return true;
}
std::string joined(const std::vector<std::string>& names) { std::string out; for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n; return out; }
bool known_layers(const TerrainSubject& at, const sp::SplineCorridor& corridor, std::string& error) {
    const std::vector<std::string> missing = sp::unknown_layers(corridor, at.doc().terrain());
    if (missing.empty()) return true;
    error = "the world " + at.world->name + " has no terrain layer " + joined(missing) + "; it has " + joined(at.doc().terrain().layers);
    return false;
}
// The person decides about strokes on an older ground, once: it is a layer of its own afterwards. False: nobody is there to ask.
bool ask_strokes(Session& s, const TerrainSubject& at, std::uint64_t strokes, std::string& on_top) {
    if (!s.ask_drop_strokes || s.asks_nobody()) return false;
    const double spacing = at.doc().grid().cell / (at.doc().terrain().samples - 1), area = std::max(1.0, std::round(static_cast<double>(strokes) * spacing * spacing));
    on_top = s.ask_drop_strokes("The ground under the corridors of " + at.world->name + " was made by an older editor. On about " + std::to_string(static_cast<std::int64_t>(area)) +
                                " square metres it differs from what the corridors give: your brush strokes, or the bed of a corridor that was changed later.\n\nNo keeps these places as they are, on top of the corridor. Yes takes them away under this corridor. Undo brings them back.") ? "drop" : "keep";
    return true;
}
CommandResult corridor_apply(Session& s, const CommandArgs& a);
// Before the points or the numbers of a corridor change: a version 1 ground is read against the corridors that made it, not the edited
// ones. False when it cannot be read now: the edit must not go ahead, or the ground is never told from a stroke again.
bool adopt_before_edit(Session& s, Subject& sub, Adoption& out, std::string& error) {
    const scene::Entity& e = *sub.entity;
    const Value* c = component(e, "SplineCorridor");
    const Value* w = c != nullptr ? c->find("world") : nullptr;
    if (w == nullptr || w->type() != Type::String || w->as_string().empty() || s.playing() || s.project() == nullptr) return true;
    std::string why, directory;
    const bool open = terrain_subject(s, out.at, why) && out.at.world->name == w->as_string();
    if (!open && !s.project()->scene_path(w->as_string(), "", directory, why)) return true;  // a world the project does not have
    if (!open) out.at.directory = directory;
    // the file says whether the corridor is read: an undo may have made it old again
    std::vector<std::uint8_t> bytes;
    if (const std::string path = platform::join(out.at.directory, "corridors.base"); platform::read_file(path, bytes) && !sp::corridor_unread(bytes, e.stable)) return true;
    const auto refuse = [&](const std::string& reason) { error = "the corridor's ground in " + w->as_string() + " was made by an older editor and has to be read before the river changes: " + reason; return false; };
    terrain::FileDiff file;
    sp::CorridorGround ground;
    if (!load_ground(out.at, file, ground, error)) return false;
    const auto mine = std::find_if(ground.corridors.begin(), ground.corridors.end(), [&](const sp::CorridorGround::Corridor& k) { return k.stable == e.stable; });
    if (mine == ground.corridors.end() || mine->adopted) return true;
    if (!open) return refuse("open the world " + w->as_string());
    const std::uint32_t r[4] = {mine->rect[0], mine->rect[1], mine->rect[2], mine->rect[3]};
    sp::OlderStrokes strokes;
    if (!adopt_ground(s, out.at, r, ground, out.any, strokes, why)) return refuse(why);
    // moved now, a bed changed and never applied could not be told from the ground below it any more
    if (strokes.all() > 0) {
        std::string answer;
        if (!ask_strokes(s, out.at, strokes.all(), answer)) { error = "apply the corridor first: " + strokes_question(strokes.all(), "spline.corridor.apply terrain=true with"); return false; }
        // applied with the answer; the edit's undo step takes it in
        const Value call(Object{{"id", Value(sub.id.str())}, {"terrain", Value(true)}, {"strokes", Value(answer)}});
        const CommandResult applied = corridor_apply(s, CommandArgs{call});
        if (!applied.ok) return refuse(applied.error);
        out = Adoption{};
        sub.entity = s.active()->doc->find(sub.id);
        return sub.entity != nullptr;
    }
    finish_ground(ground, std::move(file), out.edit);
    return true;
}
CommandResult commit_read(Session& s, scene::LocalId id, std::vector<scene::Command> batch, Object extra, Merge merge, Adoption& read) {
    extra.emplace(extra.begin(), "id", Value(id.str()));
    if (read.any) {
        CommandResult done = apply_terrain_edit(s, read.at, std::move(read.edit), std::move(batch), std::move(extra));
        if (!done.ok) return done;
        say_adopted(s, read.at, 0);
        done.value.as_object().emplace_back("edits", whole(s.edit_count()));
        return done;
    }
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), merge == Merge::Join);
    if (!r.ok) return CommandResult::fail(r.reason);
    extra.emplace_back("edits", whole(s.edit_count()));
    return CommandResult::success(Value(std::move(extra)));
}
// A bed that takes the river's own width.
bool takes_sweep_width(const sp::SplineCorridor& c) { return c.width == 0 && c.widths.empty(); }

// The corridor as it stands is what its ground shows now.
void hold_corridor(Session& s, scene::LocalId id) {
    FollowState& st = follow_state(s);
    HeldCorridor now;
    if (s.active() == nullptr || !read_held(s, *s.active()->doc, id, now)) return;
    const auto was = std::find_if(st.held.begin(), st.held.end(), [&](const HeldCorridor& h) { return h.stable == now.stable; });
    if (was != st.held.end()) *was = std::move(now); else st.held.push_back(std::move(now));
}

// The ground of one application: what the job reads and what it makes of it. It holds copies, so the documents may change meanwhile.
struct CarveWork {
    std::string directory;
    std::shared_ptr<const platform::ResolvedRoot> root;
    scene::WorldTerrain block;
    scene::WorldGrid grid;
    bool plants = false, drop = false, ok = false;
    std::uint32_t r[4] = {0, 0, 0, 0};
    std::vector<std::unique_ptr<sp::Curve>> curves;
    std::vector<sp::CorridorRun> runs;
    std::size_t mine = 0;  // the applied corridor among them
    sp::StrokeDrop strokes;
    sp::CorridorGround ground;
    terrain::FileDiff file;
    terrain::StrokeEdit edit;
    std::string error;
    void run() {
        sp::BedPlants beds;
        strokes.of = &runs[mine];
        ok = sp::prepare_corridor_ground(directory, block, grid, r, runs, ground, edit, error, root.get(), drop ? &strokes : nullptr, &beds) && (!plants || plants_step(directory, block, grid, root.get(), ground, r, beds, edit, error));
        if (ok) finish_ground(ground, std::move(file), edit);
    }
};
constexpr std::string_view kCarveJob = "corridor-ground";
void carve_landed(Session& s, const CommandResult& done);
void carve_stale(Session& s);

CommandResult apply_corridor_args(Session& s, const CommandArgs& a, bool beside) {
    if (s.playing()) return CommandResult::fail("spline.corridor.apply writes terrain files: stop play first");
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    static constexpr const char* kNumbers[] = {"width", "shoulder", "depth", "side_slope", "step", "start", "end", "softness", "noise", "noise_scale", "shoulder_strip", "bed_blend", "shoulder_blend", "bank_blend"};
    for (const char* key : kNumbers) if (!finite_arg(a, key)) return CommandResult::fail(std::string(key) + " is a number");
    sp::SplineCorridor corridor;
    (void)read_component(*sub.entity, "SplineCorridor", corridor);
    auto number = [&](const char* key, float& field) { if (a.get(key) != nullptr) field = static_cast<float>(a.num(key)); };
    number("width", corridor.width);
    number("shoulder", corridor.shoulder);
    number("depth", corridor.depth);
    number("side_slope", corridor.side_slope);
    number("step", corridor.step);
    number("start", corridor.start);
    number("end", corridor.end);
    number("softness", corridor.softness);
    number("noise", corridor.noise);
    number("noise_scale", corridor.noise_scale);
    number("shoulder_strip", corridor.shoulder_strip);
    number("bed_blend", corridor.bed_blend);
    number("shoulder_blend", corridor.shoulder_blend);
    number("bank_blend", corridor.bank_blend);
    if (const Value* v = a.get("clear_plants"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Bool) return CommandResult::fail("clear_plants is true or false");
        corridor.clear_plants = v->as_bool();
    }
    for (const CorridorLayers& l : kCorridorLayers) {
        if (const Value* v = a.get(l.one); v != nullptr && !v->is_null()) {
            if (v->type() != Type::String) return CommandResult::fail(std::string(l.one) + ": the name of a terrain layer, empty for none");
            corridor.*l.everywhere = schema::intern(v->as_string());
        }
        const Value* v = a.get(l.list);
        if (v == nullptr || v->is_null()) continue;
        NameList& list = corridor.*l.field;
        list.clear();
        const std::string rule = std::string(l.list) + ": [name, ...] of terrain layers, one per control point, or [] for none";
        if (v->type() != Type::Array) return CommandResult::fail(rule);
        for (const Value& x : v->as_array()) {
            if (x.type() != Type::String) return CommandResult::fail(rule);
            list.push_back(schema::intern(x.as_string()));
        }
    }
    for (const CorridorList& l : kCorridorLists) {
        const Value* v = a.get(l.list);
        if (v == nullptr || v->is_null()) continue;
        PointList& list = corridor.*l.field;
        list.clear();
        if (v->type() != Type::Array) return CommandResult::fail(std::string(l.list) + ": [value, ...], one per control point, or [] for none");
        for (const Value& x : v->as_array()) {
            if (!x.is_number() || !std::isfinite(x.as_double())) return CommandResult::fail(std::string(l.list) + ": [value, ...], one per control point, or [] for none");
            list.push_back(static_cast<float>(x.as_double()));
        }
    }
    const std::optional<sp::SplineSweep> sweep = sweep_of(*sub.entity);
    const sp::SplineSweep* sweep_ptr = sweep.has_value() ? &*sweep : nullptr;
    if (const std::vector<sp::Validation> issues = sp::validate_corridor_points(sub.spline.points.size(), corridor, sweep_ptr); !issues.empty()) return CommandResult::fail(refusal(issues));
    if (a.get("mode") != nullptr) {
        const std::string m = lower(a.str("mode"));
        if (m == "flatten") corridor.mode = sp::CorridorMode::Flatten;
        else if (m == "carve") corridor.mode = sp::CorridorMode::Carve;
        else if (m == "raise") corridor.mode = sp::CorridorMode::Raise;
        else return CommandResult::fail("mode: Flatten, Carve or Raise, not '" + a.str("mode") + "'");
    }
    if (a.get("shape") != nullptr) {
        const std::string m = lower(a.str("shape"));
        if (m == "smooth") corridor.shape = sp::CorridorShape::Smooth;
        else if (m == "linear") corridor.shape = sp::CorridorShape::Linear;
        else if (m == "sharp") corridor.shape = sp::CorridorShape::Sharp;
        else return CommandResult::fail("shape: Smooth, Linear or Sharp, not '" + a.str("shape") + "'");
    }
    // the grids live in the world: the control points go through the entity's world matrix
    const scene::Mat4 world = prefab_world_matrix(s, *s.active()->doc, sub.id);
    std::vector<sp::Vec3d> points;
    for (const sp::Vec3& p : sub.spline.points) points.push_back(world_point(world, p));
    const sp::Curve curve = sp::Curve::build(points, sub.spline.closed, static_cast<double>(sub.spline.tension), sub.spline.samples_per_segment);
    const Value* terrain_arg = a.get("terrain");
    if (terrain_arg != nullptr && terrain_arg->type() != Type::Bool) return CommandResult::fail("terrain must be true or false");
    if (a.flag("terrain")) {
        if (a.get("heightmaps") != nullptr) return CommandResult::fail("terrain and heightmaps are distinct corridor destinations");
        double arc[2] = {0, 0}, restore[4] = {0, 0, 0, 0};
        const Got got_arc = vector_arg(a.get("arc"), arc, 2), got_restore = vector_arg(a.get("restore"), restore, 4);
        if (got_arc == Got::Bad || (got_arc == Got::Ok && !(arc[1] > arc[0]))) return CommandResult::fail("arc: [from, to] metres along the curve in the world, from before to");
        if (got_restore == Got::Bad || (got_restore == Got::Ok && (got_arc != Got::Ok || !(restore[2] >= restore[0]) || !(restore[3] >= restore[1])))) return CommandResult::fail("restore: [x0, z0, x1, z1] world metres, with arc");
        TerrainSubject at;
        if (!terrain_subject(s, at, error)) return CommandResult::fail(error);
        // named here it is a mistake; a layer the palette lost since leaves its zone as the ground is
        for (const CorridorLayers& l : kCorridorLayers) if ((a.get(l.one) != nullptr || a.get(l.list) != nullptr) && !known_layers(at, corridor, error)) return CommandResult::fail(error);
        terrain::FileDiff file;
        sp::CorridorGround ground;
        if (!load_ground(at, file, ground, error)) return CommandResult::fail(error);
        const std::string on_top = lower(a.str("strokes"));
        if (!on_top.empty() && on_top != "keep" && on_top != "drop") return CommandResult::fail("strokes: keep or drop, not '" + a.str("strokes") + "'");
        if (const std::vector<sp::Validation> issues = sp::validate_corridor(sp::corridor_centreline(curve, corridor, sweep_ptr), {}, corridor); std::any_of(issues.begin(), issues.end(), [](const sp::Validation& v) { return v.code == "width-not-positive"; }))
            return CommandResult::fail(refusal(issues));
        std::uint32_t band[4];
        if (!sp::corridor_rect(at.doc().terrain(), at.doc().grid(), curve, corridor, band, error, sweep_ptr)) return CommandResult::fail(error);
        const std::uint64_t stable = sub.entity->stable;
        auto mine = std::find_if(ground.corridors.begin(), ground.corridors.end(), [&](const sp::CorridorGround::Corridor& c) { return c.stable == stable; });
        // the samples built again: the whole band and where it was, or with `arc` the changed stretch's new band and `restore`
        std::uint32_t r[4];
        if (got_arc == Got::Ok) {
            double box[4] = {1e300, 1e300, -1e300, -1e300};
            band_box(curve, corridor, sweep_ptr, arc[0], arc[1], box);
            if (got_restore == Got::Ok) { box[0] = std::min(box[0], restore[0]); box[1] = std::min(box[1], restore[1]); box[2] = std::max(box[2], restore[2]); box[3] = std::max(box[3], restore[3]); }
            if (!(box[2] >= box[0])) return CommandResult::success(Value(Object{{"id", Value(sub.id.str())}, {"changed", Value(std::int64_t{0})}, {"tiles", Value(Array{})}}));
            sample_rect(at, box, r);
        } else {
            for (int i = 0; i < 4; ++i) r[i] = band[i];
            if (mine != ground.corridors.end()) unite(r, mine->rect);
        }
        // an older editor's corridors this one meets are read first, against the ground as it is
        std::uint32_t reach[4] = {r[0], r[1], r[2], r[3]};
        unite(reach, band);
        if (mine != ground.corridors.end()) unite(reach, mine->rect);
        bool adopted = false;
        sp::OlderStrokes strokes;
        if (!adopt_ground(s, at, reach, ground, adopted, strokes, error)) return CommandResult::fail(error);
        std::string top = on_top;
        if (strokes.all() > 0 && top.empty() && !ask_strokes(s, at, strokes.all(), top)) return CommandResult::fail(strokes_question(strokes.all(), "spline.corridor.apply terrain=true with"));
        if (mine == ground.corridors.end()) { ground.corridors.push_back({stable, {band[0], band[1], band[2], band[3]}}); mine = ground.corridors.end() - 1; }
        else { unite(mine->rect, band); unite(mine->rect, r); }  // never smaller: whatever the corridor ever changed lies inside
        sp::SplineCorridor applied = corridor;
        applied.world = sp::SplineCorridor{}.world;
        const auto work = std::make_shared<CarveWork>();
        work->curves.push_back(std::make_unique<sp::Curve>(curve));
        const sp::CorridorRun mine_now{work->curves.front().get(), applied, sweep};
        if (!runs_for(s, ground, r, stable, &mine_now, work->curves, work->runs, work->mine, error)) return CommandResult::fail(error);
        work->directory = at.directory;
        work->root = at.root;
        work->block = at.doc().terrain();
        work->grid = at.doc().grid();
        work->plants = !at.doc().vegetation_table().empty();
        work->drop = top == "drop";
        std::copy(std::begin(r), std::end(r), std::begin(work->r));
        work->ground = std::move(ground);
        work->file = std::move(file);
        if (beside) {
            const std::string world_name = at.world->name, document = s.active()->name;
            const std::uint64_t revision = s.active()->revision;
            const auto finish = [work, id = sub.id, world_name, document, revision, adopted, strokes](Session& now) {
                follow_state(now).carving = false;
                // a click may have gone to another chunk, or a client's command be under way: the ground is written where its corridor is
                const WindowScope window(now);
                const InDocument there(now, document);
                TerrainSubject here;
                std::string why;
                // something other than a command changed the document meanwhile: the ground is built again from what it holds now
                if (now.active() == nullptr || now.active()->name != document || now.active()->revision != revision || !terrain_subject(now, here, why) || here.world->name != world_name) { carve_stale(now); return; }
                const CommandResult done = work->ok ? apply_terrain_edit(now, here, std::move(work->edit), {}, Object{}) : CommandResult::fail(work->error);
                if (done.ok) { hold_corridor(now, id); if (adopted) say_adopted(now, here, strokes.on_top - std::min(strokes.on_top, work->strokes.dropped), strokes.beside); }
                carve_landed(now, done);
            };
            if (s.start_background(kCarveJob, "Shaping the ground under " + sub.entity->name, [work] { work->run(); }, finish, error)) return CommandResult::success(Value(Object{{"beside", Value(true)}}));
        }
        work->run();
        if (!work->ok) return CommandResult::fail(work->error);
        terrain::StrokeEdit edit = std::move(work->edit);
        corridor.world = schema::intern(at.world->name);
        std::vector<scene::Command> batch;
        const Value settings = component_value("SplineCorridor", corridor);
        const Value* previous = component(*sub.entity, "SplineCorridor");
        if (previous == nullptr || core::json::write(*previous) != core::json::write(settings)) batch.push_back(scene::cmd_set_component(sub.id, "SplineCorridor", settings));
        CommandResult done = apply_terrain_edit(s, at, std::move(edit), std::move(batch), Object{{"id", Value(sub.id.str())}});
        if (done.ok) hold_corridor(s, sub.id);
        if (done.ok && adopted) say_adopted(s, at, strokes.on_top - std::min(strokes.on_top, work->strokes.dropped), strokes.beside);
        return done;
    }
    if (a.get("strokes") != nullptr) return CommandResult::fail("strokes goes with terrain=true");
    if (corridor.softness > 0 || corridor.noise > 0) return CommandResult::fail("softness and noise go with terrain=true: heightmap files keep no ground below the corridor, so a second application would round and shift them again");
    if (sp::lays_layers(corridor) || corridor.clear_plants) return CommandResult::fail("ground layers and clear_plants go with terrain=true: heightmap files hold heights alone");
    const Value* maps = a.get("heightmaps");
    if (maps == nullptr || maps->type() != Type::Array || maps->as_array().empty()) return CommandResult::fail("heightmaps: [{\"path\": \"terrain/a.png\", \"origin\": [x, z], \"spacing\": metres}, ...] (16-bit PNGs, paths relative to assets/)");
    const auto work = std::make_shared<HeightFiles>();
    for (const Value& m : maps->as_array()) {
        const Value* path = m.type() == Type::Object ? m.find("path") : nullptr;
        if (path == nullptr || path->type() != Type::String || path->as_string().empty()) return CommandResult::fail("heightmaps: each entry names a path");
        HeightFiles::One one;
        one.path = path->as_string();
        if (!assets_path(s, "heightmaps", one.path, one.file, error)) return CommandResult::fail(error);
        double origin[2] = {0, 0};
        if (vector_arg(m.find("origin"), origin, 2) == Got::Bad) return CommandResult::fail("heightmaps: origin is [x, z] in metres");
        one.origin_x = origin[0];
        one.origin_z = origin[1];
        const auto given = [&](const char* key, double& field) { if (const Value* v = m.find(key); v != nullptr && v->is_number() && std::isfinite(v->as_double())) field = v->as_double(); };
        given("spacing", one.spacing);
        given("height_scale", one.height_scale);
        given("height_offset", one.height_offset);
        if (!(one.spacing > 0)) return CommandResult::fail("heightmaps: spacing is metres between samples and must be greater than 0");
        work->files.push_back(std::move(one));
    }
    work->curve = std::make_unique<sp::Curve>(curve);
    work->corridor = corridor;
    work->sweep = sweep;
    CommandArgs asked = a;
    asked.params.set("id", Value(sub.id.str()));
    const std::string document = s.active()->name, basis = corridor_basis(s, *sub.entity, sub.id);
    return looked_first(s, "spline.corridor.apply", asked, "Shape the height maps under " + sub.entity->name, [work] { work->run(); }, [work, asked, document, basis, id = sub.id](Session& to) {
        if (!work->error.empty()) return CommandResult::fail(work->error);
        const InDocument there(to, document);
        const scene::Entity* const now = to.active() != nullptr && to.active()->name == document ? to.active()->doc->find(id) : nullptr;
        if (now == nullptr) return CommandResult::fail("the spline is gone since the height maps were read, nothing was changed");
        if (corridor_basis(to, *now, id) != basis) return to.run("spline.corridor.apply", asked.params);
        // the corridor's settings are part of the one edit: undo puts the files and the component back together
        const scene::Command settings = scene::cmd_set_component(id, "SplineCorridor", component_value("SplineCorridor", work->corridor));
        FilePlan plan("Shape the height maps under " + now->name);
        for (HeightFiles::One& f : work->files) if (f.changed != 0) plan.write("assets/" + f.path, std::move(f.after), f.read_as);
        const std::size_t written = plan.weight();
        Object extra{{"changed", whole(work->changed)}, {"files_written", whole(written)}, {"files", Value(work->answer())}};
        if (written == 0) return commit(to, id, {settings}, std::move(extra));
        return files_first(to, "spline.corridor.apply", asked, std::move(plan), [id, extra = std::move(extra)](Session& in, const scene::Result& r) {
            if (!r.ok) return CommandResult::fail(r.reason);
            Object o = extra;
            o.emplace(o.begin(), "id", Value(id.str()));
            o.emplace_back("edits", whole(in.edit_count()));
            return CommandResult::success(Value(std::move(o)));
        }, [settings, id](const scene::Document& doc) { return doc.find(id) != nullptr ? std::optional<scene::Command>(settings) : std::nullopt; });
    });
}
CommandResult corridor_apply(Session& s, const CommandArgs& a) { return apply_corridor_args(s, a, false); }

// Sets the corridor's numbers at the named control points: a list set for the first time holds the corridor's value everywhere else.
CommandResult corridor_point(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    sp::SplineCorridor corridor;
    if (!read_component(*sub.entity, "SplineCorridor", corridor)) return CommandResult::fail("entity " + sub.id.str() + " has no SplineCorridor: run spline.corridor.apply first");
    const std::size_t n = sub.spline.points.size();
    std::vector<std::size_t> indices;
    if (!indices_arg(a, n, indices, error, "the control point whose corridor to set")) return CommandResult::fail(error);
    Adoption read;
    if (!adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
    const std::optional<sp::SplineSweep> sweep = sweep_of(*sub.entity);
    const sp::SplineSweep* sweep_ptr = sweep.has_value() ? &*sweep : nullptr;
    const sp::SplineCorridor before = corridor;
    std::vector<sp::Vec3d> points;
    const scene::Mat4 world = prefab_world_matrix(s, *s.active()->doc, sub.id);
    for (const sp::Vec3& p : sub.spline.points) points.push_back(world_point(world, p));
    const sp::Curve curve = sp::Curve::build(points, sub.spline.closed, static_cast<double>(sub.spline.tension), sub.spline.samples_per_segment);
    Object lists;
    for (const CorridorList& l : kCorridorLists) {
        const Value* v = a.get(l.one);
        if (v == nullptr || v->is_null()) continue;
        const double number = v->type() == Type::Bool ? (v->as_bool() ? 1.0 : 0.0) : v->is_number() ? v->as_double() : std::numeric_limits<double>::quiet_NaN();
        if (!std::isfinite(number)) return CommandResult::fail(std::string(l.one) + " is a number");
        PointList& list = corridor.*l.field;
        const float everywhere = l.everywhere != nullptr ? corridor.*l.everywhere : 0.0f;
        if (list.size() > n) list.resize(n);
        const bool from_sweep = l.field == &sp::SplineCorridor::widths && list.empty() && corridor.width == 0;
        const float fill = list.empty() ? everywhere : list[list.size() - 1];
        // a bed that took the sweep's width keeps the width it has at the other points
        while (list.size() < n) list.push_back(from_sweep ? static_cast<float>(sp::corridor_section_at(curve, before, sweep_ptr, list.size()).width) : fill);
        for (const std::size_t i : indices) list[i] = static_cast<float>(number);
        lists.emplace_back(l.list, floats_value(list));
    }
    bool layers = false;
    for (const CorridorLayers& l : kCorridorLayers) {
        const Value* v = a.get(l.one);
        if (v == nullptr || v->is_null()) continue;
        if (v->type() != Type::String) return CommandResult::fail(std::string(l.one) + ": the name of a terrain layer, empty for none");
        NameList& list = corridor.*l.field;
        if (list.size() > n) list.resize(n);
        const schema::StringId fill = list.empty() ? corridor.*l.everywhere : list[list.size() - 1];
        while (list.size() < n) list.push_back(fill);
        for (const std::size_t i : indices) list[i] = schema::intern(v->as_string());
        lists.emplace_back(l.list, names_value(list));
        layers = true;
    }
    if (lists.empty()) return CommandResult::fail("pass at least one of width, depth, shoulder, side_slope, bowl, lean, drop, bed_layer, shoulder_layer, bank_layer, bed_blend, shoulder_blend and bank_blend");
    if (TerrainSubject at; layers && terrain_subject(s, at, error) && !known_layers(at, corridor, error)) return CommandResult::fail(error);
    if (const std::vector<sp::Validation> issues = sp::validate_corridor_points(n, corridor, sweep_ptr); !issues.empty()) return CommandResult::fail(refusal(issues));
    Object extra{{"index", whole(indices.front())}, {"indices", index_list(indices)}};
    for (const auto& [key, value] : lists) extra.emplace_back(key, value);
    const Merge merge = merge_arg(a);
    std::vector<scene::Command> batch;
    if (merge == Merge::None) batch.push_back(scene::cmd_set_component(sub.id, "SplineCorridor", component_value("SplineCorridor", corridor)));
    else for (const auto& [key, value] : lists) batch.push_back(scene::cmd_set_property(sub.id, "SplineCorridor", key, value));
    return commit_read(s, sub.id, std::move(batch), std::move(extra), merge, read);
}

// ---- the ground follows an edit ---------------------------------------------------------------------------------------------

std::size_t entities_open(Session& s) { std::size_t n = 0; for (const auto& d : s.documents()) n += d->doc->entity_count(); return n; }
void look_for_mouths(Session& s) {
    FollowState& st = follow_state(s);
    st.mouths.clear();
    st.nowhere.clear();
    st.entities = entities_open(s);
    for (const auto& d : s.documents()) {
        if (s.world_editing() == nullptr && d.get() != s.active()) continue;
        for (const scene::LocalId id : d->doc->all()) if (const scene::Entity* e = d->doc->find(id); e->components.contains("SplineMouth")) st.mouths.push_back(e->stable);
    }
}
// Looks once for the corridors that hold ground of the open world; again after an undo and when other documents are open.
void look_for_corridors(Session& s) {
    FollowState& st = follow_state(s);
    TerrainSubject at;
    std::string ignored;
    std::vector<const void*> documents;
    for (const auto& d : s.documents()) documents.push_back(d->doc.get());
    if (st.looked && st.documents == documents) return;
    st.looked = true;
    st.documents = std::move(documents);
    st.held.clear();
    look_for_mouths(s);
    if (s.playing() || !terrain_subject(s, at, ignored) || !terrain::tile_file_exists(platform::join(at.directory, "corridors.base"))) return;
    st.directory = at.directory;
    for (const auto& d : s.documents())
        for (const scene::LocalId e : d->doc->all())
            if (HeldCorridor h; d->doc->find(e)->components.contains("SplineCorridor") && read_held(s, *d->doc, e, h) && at.world->name == schema::intern_text(h.corridor.world)) st.held.push_back(std::move(h));
}

// What an edit changed of a corridor: stretches of the curve now and of the curve before, or all of it.
struct Stretch { bool any = false, whole = false; std::vector<std::size_t> now, before; };
Stretch stretch_of(const HeldCorridor& was, const HeldCorridor& now) {
    Stretch out;
    const bool points = was.spline_text != now.spline_text, sweep = was.sweep_text != now.sweep_text && (was.takes_the_sweeps_width() || now.takes_the_sweeps_width());
    out.any = points || sweep || was.corridor_text != now.corridor_text || was.mouth_text != now.mouth_text || std::memcmp(&was.matrix, &now.matrix, sizeof was.matrix) != 0;
    out.whole = was.mouth_text != now.mouth_text || std::memcmp(&was.matrix, &now.matrix, sizeof was.matrix) != 0 || was.spline.closed != now.spline.closed || was.spline.tension != now.spline.tension || was.spline.samples_per_segment != now.spline.samples_per_segment;
    if (!out.any || out.whole) return out;
    const std::size_t a = was.spline.points.size(), b = now.spline.points.size();
    // the corridor's own numbers: its lists go along with a point that comes or goes, anything else is the whole band
    if (was.corridor_text != now.corridor_text && a == b) {
        sp::SplineCorridor plain = was.corridor;
        for (const CorridorList& l : kCorridorLists) plain.*l.field = now.corridor.*l.field;
        for (const CorridorLayers& l : kCorridorLayers) plain.*l.field = now.corridor.*l.field;
        if (core::json::write(component_value("SplineCorridor", plain)) != core::json::write(component_value("SplineCorridor", now.corridor)) || was.takes_the_sweeps_width() != now.takes_the_sweeps_width()) { out.whole = true; return out; }
        const sp::Curve curve_was = was.curve(), curve_now = now.curve();
        for (std::size_t i = 0; i < a; ++i) {
            const sp::CorridorSection x = sp::corridor_section_at(curve_was, was.corridor, nullptr, i), y = sp::corridor_section_at(curve_now, now.corridor, nullptr, i);
            const auto other = [i, &was, &now](const auto& l) {
                const auto at = [&](const sp::SplineCorridor& c) { const auto& list = c.*l.field; return list.empty() ? (l.everywhere != nullptr ? c.*l.everywhere : typename std::decay_t<decltype(list)>::value_type{}) : list[std::min(i, list.size() - 1)]; };
                return !(at(was.corridor) == at(now.corridor));
            };
            // widths and the rest of the section are compared as the bed takes them
            if (std::memcmp(&x, &y, sizeof x) != 0 || std::any_of(std::begin(kCorridorLists) + 6, std::end(kCorridorLists), other) || std::any_of(std::begin(kCorridorLayers), std::end(kCorridorLayers), other)) { out.now.push_back(i); out.before.push_back(i); }
        }
    }
    if (sweep && a == b) {
        const auto &x = was.sweep, &y = now.sweep;
        if (!x.has_value() || !y.has_value() || x->widths.size() != y->widths.size() || x->widths.empty()) { out.whole = true; return out; }
        for (std::size_t i = 0; i < x->widths.size(); ++i) if (x->widths[i] != y->widths[i]) { out.now.push_back(std::min(i, b - 1)); out.before.push_back(std::min(i, a - 1)); }
    }
    if (!points) { out.any = !out.now.empty(); return out; }
    const auto same = [&](std::size_t i, std::size_t j) { const sp::Vec3 &p = was.spline.points[i], &q = now.spline.points[j]; return p.x == q.x && p.y == q.y && p.z == q.z; };
    if (a == b) {
        for (std::size_t i = 0; i < a; ++i) if (!same(i, i)) { out.now.push_back(i); out.before.push_back(i); }
        out.any = !out.now.empty();
        return out;
    }
    std::size_t head = 0, tail = 0;
    while (head < std::min(a, b) && same(head, head)) ++head;
    while (tail < std::min(a, b) - head && same(a - 1 - tail, b - 1 - tail)) ++tail;
    // the neighbours of what came or went are changed too: their tangents are
    const auto range = [&](std::size_t n, std::vector<std::size_t>& list) { for (std::size_t i = head > 0 ? head - 1 : 0; i <= n - tail && i < n; ++i) list.push_back(i); };
    range(a, out.before);
    range(b, out.now);
    return out;
}
void stretch_box(const HeldCorridor& c, const std::vector<std::size_t>& points, double& from, double& to, double box[4]) {
    const sp::Curve curve = c.curve();
    if (curve.empty()) return;
    for (const std::size_t i : points) {
        const auto [lo, hi] = sp::point_window(curve, i);
        from = std::min(from, lo); to = std::max(to, hi);
        band_box(curve, c.corridor, c.sweep.has_value() ? &*c.sweep : nullptr, lo, hi, box);
    }
}

// The ground written in the undo step of the edit that has just run; `beside` leaves the building to a job and is true when it runs.
bool follow_edit(Session& s, const HeldCorridor& was, const HeldCorridor& now, const Stretch& what, bool beside) {
    FollowState& st = follow_state(s);
    Object args{{"id", Value(now.id.str())}, {"terrain", Value(true)}};
    if (!s.ask_drop_strokes || s.asks_nobody()) args.emplace_back("strokes", Value("keep"));
    if (!what.whole) {
        double from = 1e300, to = -1e300, ignored[2] = {1e300, -1e300}, box[4] = {1e300, 1e300, -1e300, -1e300}, unused[4] = {1e300, 1e300, -1e300, -1e300};
        stretch_box(now, what.now, from, to, unused);
        stretch_box(was, what.before, ignored[0], ignored[1], box);
        if (to > from) args.emplace_back("arc", Value(Array{Value(from), Value(to)}));
        if (to > from && box[2] >= box[0]) args.emplace_back("restore", number_array({box[0], box[1], box[2], box[3]}));
    }
    st.began_ns = platform::monotonic_ns();
    const InDocument there(s, now.document);
    const Value call(std::move(args));
    const CommandResult r = apply_corridor_args(s, CommandArgs{call}, beside);
    if (r.ok && r.value.find("beside") != nullptr) return true;
    st.ms = static_cast<double>(platform::monotonic_ns() - st.began_ns) / 1e6;
    if (!r.ok) { s.log(core::Severity::Warning, "editor", "the corridor did not follow the edit: " + r.error); return false; }
    s.join_own(st.began);
    return false;
}

// The ground of the drag as it stands, asked for on a job; the frame shows it.
void follow_live(Session& s, const HeldCorridor& was, const HeldCorridor& now, const Stretch& what) {
    FollowState& st = follow_state(s);
    TerrainEditing* editing = scene_view(s).terrain_editing();
    TerrainSubject at;
    std::string error;
    if (editing == nullptr || !terrain_subject(s, at, error)) return;
    if (st.ground == nullptr) {
        terrain::FileDiff file;
        auto ground = std::make_shared<sp::CorridorGround>();
        sp::OlderStrokes strokes;
        bool adopted = false;
        const sp::Curve curve = was.curve();
        std::uint32_t old[4];
        if (!load_ground(at, file, *ground, error) || !sp::corridor_rect(at.doc().terrain(), at.doc().grid(), curve, was.corridor, old, error, was.sweep.has_value() ? &*was.sweep : nullptr) ||
            !adopt_ground(s, at, old, *ground, adopted, strokes, error)) { s.log(core::Severity::Warning, "editor", "corridor: " + error); return; }
        st.ground = std::move(ground);
    }
    std::uint32_t r[4] = {~0u, ~0u, 0, 0};
    if (what.whole) {
        const sp::Curve curve = now.curve();
        if (!sp::corridor_rect(at.doc().terrain(), at.doc().grid(), curve, now.corridor, r, error, now.sweep.has_value() ? &*now.sweep : nullptr)) return;
        for (const sp::CorridorGround::Corridor& c : st.ground->corridors) if (c.stable == now.stable) unite(r, c.rect);
    } else {
        double from = 1e300, to = -1e300, box[4] = {1e300, 1e300, -1e300, -1e300};
        stretch_box(now, what.now, from, to, box);
        stretch_box(was, what.before, from, to, box);
        if (!(box[2] >= box[0])) return;
        sample_rect(at, box, r);
    }
    unite(st.touched, r);
    CorridorStep step;
    std::size_t none = 0;
    if (!runs_for(s, *st.ground, st.touched, 0, nullptr, step.curves, step.runs, none, error)) { s.log(core::Severity::Warning, "editor", "corridor: " + error); return; }
    step.directory = at.directory;
    step.block = at.doc().terrain();
    step.grid = at.doc().grid();
    step.root = at.root;
    step.ground = st.ground;
    step.plants = !at.doc().vegetation_table().empty();
    step.rect = terrain::GlobalRect{r[0], r[1], r[2], r[3]};
    editing->follow_corridor(std::move(step));
}

void follow_changes(Session& s, bool live, bool beside = false, std::size_t from = 0) {
    FollowState& st = follow_state(s);
    if (st.running || s.playing()) return;
    st.running = true;
    for (std::size_t i = from; i < st.held.size(); ++i) {
        const HeldCorridor was = st.held[i];
        HeldCorridor now;
        if (was.gone) continue;
        if (!read_held_now(s, was, now)) { st.held[i].gone = !live; continue; }
        if (now.corridor.world != was.corridor.world) { if (!live) st.held[i] = std::move(now); continue; }  // names another world by hand: no ground of this one
        if (live) end_at_mouth(s, now);
        const Stretch what = stretch_of(was, now);
        if (!what.any) { if (!live) st.held[i] = std::move(now); continue; }
        if (live) follow_live(s, was, now, what);
        else if (follow_edit(s, was, now, what, beside)) { st.carving = true; st.next = i + 1; break; }
    }
    st.running = false;
}

// A millimetre is the rounding of a second solve, not a move.
bool same_place(const sp::SplineMouth& a, const sp::SplineMouth& b) {
    const auto near = [](const sp::Vec3d& p, const sp::Vec3d& q) { return std::max({std::fabs(p.x - q.x), std::fabs(p.y - q.y), std::fabs(p.z - q.z)}) <= 1e-3; };
    return a.target.id == b.target.id && a.kind == b.kind && std::fabs(a.level - b.level) <= 1e-3 && near(a.end, b.end) && near(a.left, b.left) && near(a.right, b.right) &&
           near(a.downstream, b.downstream) && near(a.edge_left, b.edge_left) && near(a.edge_right, b.edge_right);
}
// Rivers whose water moved, or whose own course did, end on its edge again: written in the undo step of the edit. A river whose document has
// another undo history than the edited one waits for the next edit there.
void follow_mouths(Session& s) {
    FollowState& st = follow_state(s);
    if (st.running || st.mouths.empty() || s.playing() || s.active() == nullptr) return;
    std::map<std::string, std::vector<scene::Command>> batches;  // by document
    for (const std::uint64_t stable : st.mouths) {
        const auto [doc, e] = find_stable(s, stable);
        sp::Spline spline;
        sp::SplineMouth was, mouth;
        if (e == nullptr || !read_component(*e, "Spline", spline) || !read_component(*e, "SplineMouth", was)) continue;
        const std::string document = name_of(s, doc);
        if (document != s.active()->name && !(s.in_edited_world(document) && s.in_edited_world(s.active()->name))) continue;
        const std::string points = core::json::write(points_value(spline));
        std::string ignored;
        if (!end_at_mouth(s, *doc, *e, prefab_world_matrix(s, *doc, e->id), spline, mouth, ignored)) continue;
        const bool moved = core::json::write(points_value(spline)) != points;
        if (!moved && same_place(was, mouth)) continue;
        std::vector<scene::Command>& batch = batches[document];
        if (moved) batch.push_back(scene::cmd_set_property(e->id, "Spline", "points", points_value(spline)));
        batch.push_back(scene::cmd_set_component(e->id, "SplineMouth", component_value("SplineMouth", mouth)));
    }
    st.running = true;
    for (auto& [document, batch] : batches) {
        const InDocument there(s, document);
        const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), false);
        if (!r.ok) s.log(core::Severity::Warning, "editor", "a river's mouth did not follow the edit: " + r.reason);
        else s.join_own(st.began);
    }
    st.running = false;
}

// The drag's ground is in the files, or stays as it was: the drawn tiles show the files again.
void show_the_files(Session& s) {
    if (TerrainEditing* editing = scene_view(s).terrain_editing(); editing != nullptr) editing->end_corridor();
}
void follow_on(Session& s, std::size_t from) {
    follow_changes(s, false, true, from);
    if (!follow_state(s).carving) show_the_files(s);
}
void carve_landed(Session& s, const CommandResult& done) {
    FollowState& st = follow_state(s);
    st.ms = static_cast<double>(platform::monotonic_ns() - st.began_ns) / 1e6;
    if (!done.ok) s.log(core::Severity::Warning, "editor", "the corridor did not follow the edit: " + done.error);
    else s.join_own(st.began);
    follow_on(s, st.next);
}
void carve_stale(Session& s) {
    if (follow_state(s).looked && s.active() != nullptr) follow_changes(s, false);
    show_the_files(s);
}
void before_any_edit(Session& s) {
    if (follow_state(s).running) return;
    // a drag let go before a client's command ends as the person's own step
    if (follow_state(s).live && s.seat() != nullptr && !s.pointer_drag_active()) corridor_follow_end(s);
    corridor_follow_finish(s);
    if (!follow_state(s).live) look_for_corridors(s);
}
void after_any_edit(Session& s, std::string_view command, const Session::EditMark& began) {
    FollowState& st = follow_state(s);
    if (st.running) return;
    if (command == "edit.undo" || command == "edit.redo") {  // the step brought its ground along; a client's leaves the person's drag to follow
        if (!st.live || s.seat() == nullptr) st.looked = false;
        return;
    }
    if (command == "spline.mouth" || command == "component.add" || entities_open(s) != st.entities) look_for_mouths(s);
    if (st.held.empty() && st.mouths.empty()) return;
    if (s.pointer_drag_active() && (st.live || s.seat() == nullptr)) {  // the pointer is the person's
        if (!st.live) { st.live = true; st.began = began; }
        follow_changes(s, true);
        return;
    }
    if (st.live) { corridor_follow_end(s); return; }
    st.began = began;
    st.ms = -1;
    follow_mouths(s);
    follow_changes(s, false, command == "terrain.copy" && s.beside_frame());  // a copy holds no frame, nor does the ground of a river it moved
}
// A drag that ended without a command: the gizmo's release.
void follow_tick(Session& s) { if (follow_state(s).live && !s.pointer_drag_active()) corridor_follow_end(s); }
void forget_corridors(Session& s) { corridor_follow_finish(s); FollowState& st = follow_state(s); st = FollowState{}; }

// ---- spline.corridor.preset ---------------------------------------------------------------------------------------------------

// The corridor of a kind of water: its sections vary along the river by the place in the world, so the same river gets the same bed.
CommandResult corridor_preset(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    const std::string name = lower(a.str("preset"));
    const bool mountain = name == "mountain-stream", swamp = name == "swamp-stream", beach = name == "beach-mouth";
    if (!mountain && !swamp && !beach) return CommandResult::fail("preset: mountain-stream, swamp-stream or beach-mouth, not '" + a.str("preset") + "'");
    Adoption read;
    if (!a.flag("terrain") && !adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
    const sp::Curve curve = world_curve(prefab_world_matrix(s, *s.active()->doc, sub.id), sub.spline);
    const std::span<const sp::Vec3d> points = curve.points();
    const std::size_t n = points.size();
    if (n < 2 || curve.empty()) return CommandResult::fail("the spline has no length");
    const std::optional<sp::SplineSweep> sweep = sweep_of(*sub.entity);
    const double wide = a.get("width") != nullptr ? a.num("width") : sweep.has_value() ? 0 : mountain ? 4 : swamp ? 6 : 8;
    if (!std::isfinite(wide) || wide < 0) return CommandResult::fail("width is metres, 0 or more");
    // between -1 and 1, by place
    const auto vary = [&](std::size_t i, std::uint32_t seed) { return std::clamp(1.6 * terrain::lattice_noise(points[i].x / 23.0 + 0.37, points[i].z / 23.0 + 0.61, seed), -1.0, 1.0); };
    std::vector<double> widths, depths, shoulders, slopes, bowls, leans, drops(n, 0);
    for (std::size_t i = 0; i + 1 < n && mountain; ++i) {
        const double x = points[i + 1].x - points[i].x, z = points[i + 1].z - points[i].z, run = std::sqrt(x * x + z * z), fall = points[i].y - points[i + 1].y;
        // two in a row where it is steep, else by place, so the pools are no even chain
        drops[i] = fall > 0.4 && fall > 0.08 * run && (i == 0 || drops[i - 1] == 0 || fall > 0.16 * run || vary(i, 16) > 0.4) ? 1 : 0;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const double u = curve.distance_at_segment(std::min(i, curve.segment_count())) / curve.length(), mouth = std::clamp((u - 0.55) / 0.45, 0.0, 1.0), open = mouth * mouth * (3 - 2 * mouth);
        const bool pool = i > 0 && drops[i - 1] != 0;
        const double dug = pool ? std::clamp(0.7 + 0.4 * (points[i - 1].y - points[i].y) + 0.25 * vary(i, 17), 0.8, 1.8) : 0;
        if (wide > 0) widths.push_back(wide * (mountain ? (pool ? 1.4 + 0.3 * vary(i, 11) : 1 + 0.25 * vary(i, 11)) : swamp ? 1 + 0.45 * vary(i, 11) : 1 + 2 * open));
        depths.push_back(mountain ? (pool ? dug : 0.55 + 0.15 * vary(i, 12)) : swamp ? 0.5 + 0.2 * vary(i, 12) : 0.8 - 0.5 * open);
        shoulders.push_back(mountain ? 5 + 2 * vary(i, 13) : swamp ? 11 + 3 * vary(i, 13) : 6 + 10 * open);
        slopes.push_back(mountain ? 0.9 + 0.35 * vary(i, 14) : swamp ? 0.16 + 0.05 * vary(i, 14) : 0.5 - 0.42 * open);
        bowls.push_back(mountain ? 0.45 : swamp ? 0.85 : 0.7);
        leans.push_back((mountain ? 0.5 : 0.7) * vary(i, 15));
    }
    Object args;
    for (const auto& [key, v] : a.params.as_object()) if (key != "preset" && key != "width") args.emplace_back(key, v);
    const auto number = [&](const char* key, double v) { args.emplace_back(key, Value(v)); };
    number("width", wide); number("depth", mountain ? 0.55 : swamp ? 0.5 : 0.8); number("shoulder", mountain ? 5 : swamp ? 11 : 6); number("side_slope", mountain ? 0.9 : swamp ? 0.16 : 0.5);
    number("step", 1); number("softness", mountain ? 0.8 : swamp ? 3 : 2.5); number("noise", mountain ? 0.7 : swamp ? 1.8 : 1.2); number("noise_scale", mountain ? 5 : swamp ? 11 : 9);
    args.emplace_back("mode", Value("Carve"));
    args.emplace_back("shape", Value("Smooth"));
    args.emplace_back("clear_plants", Value(true));
    number("shoulder_strip", mountain ? 1.5 : swamp ? 3 : 4); number("bed_blend", mountain ? 1 : swamp ? 2 : 3); number("shoulder_blend", mountain ? 1.5 : swamp ? 3 : 4); number("bank_blend", mountain ? 2 : swamp ? 4 : 5);
    // the first of the world's layers whose name holds one of a zone's words, in the order of the words; a zone without one keeps the ground
    std::vector<std::string> palette;
    if (TerrainSubject at; terrain_subject(s, at, error)) palette = at.doc().terrain().layers;
    const auto layer = [&](const char* key, std::initializer_list<const char*> words) {
        for (const char* word : words) for (const std::string& known : palette) if (lower(known).find(word) != std::string::npos) { args.emplace_back(key, Value(known)); return; }
        args.emplace_back(key, Value(""));
    };
    if (mountain) { layer("bed_layer", {"pebble", "gravel", "cobble", "stone", "rock"}); layer("shoulder_layer", {"gravel", "pebble", "stone", "rock"}); layer("bank_layer", {"rock", "cliff", "dirt", "soil", "earth"}); }
    else if (swamp) { layer("bed_layer", {"mud", "swamp", "marsh", "silt", "clay"}); layer("shoulder_layer", {"mud", "swamp", "marsh", "peat", "moss"}); layer("bank_layer", {"moss", "marsh", "swamp", "dirt", "soil", "earth"}); }
    else { layer("bed_layer", {"wet sand", "sand", "gravel"}); layer("shoulder_layer", {"sand", "beach"}); layer("bank_layer", {"sand", "beach", "dune"}); }
    for (const CorridorLayers& l : kCorridorLayers) args.emplace_back(l.list, Value(Array{}));
    for (const char* key : {"bed_blends", "shoulder_blends", "bank_blends"}) args.emplace_back(key, Value(Array{}));
    const std::pair<const char*, const std::vector<double>*> lists[] = {{"widths", &widths}, {"depths", &depths}, {"shoulders", &shoulders}, {"side_slopes", &slopes}, {"bowls", &bowls}, {"leans", &leans}, {"drops", &drops}};
    for (const auto& [key, list] : lists) args.emplace_back(key, number_array(*list));
    const Value call(std::move(args));
    if (a.flag("terrain")) return corridor_apply(s, CommandArgs{call});
    sp::SplineCorridor corridor;
    (void)read_component(*sub.entity, "SplineCorridor", corridor);
    Value set = component_value("SplineCorridor", corridor);
    for (const auto& [key, v] : call.as_object()) if (Value* field = set.find(key); field != nullptr) *field = v;
    return commit_read(s, sub.id, {scene::cmd_set_component(sub.id, "SplineCorridor", std::move(set))}, Object{{"preset", Value(name)}}, Merge::None, read);
}

// ---- spline.mouth --------------------------------------------------------------------------------------------------------------

// The water nearest to the river's end: a river or a lake whose edge is within `far` metres, else the sea. `why` names the nearest refused one.
Found nearest_water(Session& s, const scene::Entity& self, const sp::Curve& river, double width, double far, std::string& why) {
    Found best, sea;
    double least = far, refused_at = std::numeric_limits<double>::infinity();
    const sp::Vec3d last = river.points().back();
    for (const auto& d : s.documents())
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity* e = d->doc->find(id);
            if (e->stable == self.stable) continue;
            const bool ocean = component(*e, "Ocean") != nullptr;
            if (!ocean && component(*e, "Water") == nullptr) continue;
            sp::SplineMouth mouth;
            std::string refused;
            if (!solve_mouth(s, {d->doc.get(), e}, river, width, mouth, refused)) {
                const sp::Vec3d at = world_point(prefab_world_matrix(s, *d->doc, id), {});
                if (const double away = std::hypot(at.x - last.x, at.z - last.z); away < refused_at) { refused_at = away; why = "'" + e->name + "': " + refused; }
                continue;
            }
            if (ocean) { sea = {d->doc.get(), e}; continue; }
            const double x = mouth.end.x - last.x, y = mouth.end.y - last.y, z = mouth.end.z - last.z, away = std::sqrt(x * x + y * y + z * z);
            if (away < least) { least = away; best = {d->doc.get(), e}; }
        }
    return best.entity != nullptr ? best : sea;
}

CommandResult spline_mouth(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    const scene::Document& doc = *s.active()->doc;
    const std::string into = a.str("into");
    Adoption read;
    if (into == "none") {
        if (component(*sub.entity, "SplineMouth") == nullptr) return CommandResult::fail("the spline has no mouth");
        if (!adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
        return commit_read(s, sub.id, {scene::cmd_remove_component(sub.id, "SplineMouth")}, {}, Merge::None, read);
    }
    if (!adopt_before_edit(s, sub, read, error)) return CommandResult::fail(error);
    if (sub.spline.points.size() < 2) return CommandResult::fail("a river of one point has no end");
    const scene::Mat4 m = prefab_world_matrix(s, doc, sub.id);
    const sp::Curve river = world_curve(m, sub.spline);
    sp::SplineCorridor corridor;
    (void)read_component(*sub.entity, "SplineCorridor", corridor);
    const double width = end_width(river, sweep_of(*sub.entity), corridor);
    Found target;
    if (into.empty()) {
        std::string why;
        target = nearest_water(s, *sub.entity, river, width, 50, why);
        if (target.entity == nullptr && !why.empty()) return CommandResult::fail("the spline ends in no water near it, " + why);
        if (target.entity == nullptr) return CommandResult::fail("no river or lake within 50 m of the spline's end and no ocean: name the water with into; a swept spline is found as a river once it has Water of the kind River");
    } else {
        std::uint64_t stable = 0;
        if (scene::parse_stable_ref(into, stable)) target = find_stable(s, stable);
        else target = {&doc, doc.find(scene::LocalId::parse(into))};
        if (target.entity == nullptr) return CommandResult::fail("into: no entity " + into);
        if (target.entity->stable == sub.entity->stable) return CommandResult::fail("a river does not end in itself");
    }
    // rivers that end in each other, directly or through others, have no height between them
    Found next = target;
    for (int i = 0;; ++i) {
        sp::SplineMouth onward;
        if (next.entity == nullptr || !read_component(*next.entity, "SplineMouth", onward)) break;
        if (i == kMouthsInARow) return CommandResult::fail("more than " + std::to_string(kMouthsInARow + 1) + " rivers in a row from '" + target.entity->name + "' on: a river's end is followed through no more");
        next = receiver_of(s, *next.doc, onward);
        if (next.entity != nullptr && next.entity->stable == sub.entity->stable) return CommandResult::fail("'" + target.entity->name + "' already ends in this river" + (i == 0 ? "" : ", by way of others"));
    }
    sp::SplineMouth mouth;
    if (!solve_mouth(s, target, river, width, mouth, error)) return CommandResult::fail(error);
    const bool local = target.doc == &doc && target.entity->stable < (std::uint64_t{1} << 30);
    if (!local && target.entity->stable < (std::uint64_t{1} << 30)) return CommandResult::fail("'" + target.entity->name + "' has no stable id another scene can name");
    mouth.target.id = local ? target.entity->id.value : target.entity->stable;
    sp::Spline spline = sub.spline;
    spline.points[spline.points.size() - 1] = local_point(m, mouth.end);
    const double before = world_point(m, spline.points[spline.points.size() - 2]).y;
    std::vector<scene::Command> batch{scene::cmd_set_property(sub.id, "Spline", "points", points_value(spline)), scene::cmd_set_component(sub.id, "SplineMouth", component_value("SplineMouth", mouth))};
    static constexpr const char* kKinds[] = {"River", "Lake", "Sea"};
    Object out{{"into", Value(target.entity->name)}, {"kind", Value(kKinds[static_cast<std::size_t>(mouth.kind)])}, {"level", Value(mouth.level)}, {"end", number_array({mouth.end.x, mouth.end.y, mouth.end.z})}};
    if (before < mouth.level) out.emplace_back("warning", Value("the point before the end lies " + std::to_string(mouth.level - before) + " m below the water the river ends in: it would run uphill"));
    return commit_read(s, sub.id, std::move(batch), std::move(out), Merge::None, read);
}

// ---- spline.info -------------------------------------------------------------------------------------------------------------

// The ground of the corridors among `ids` back: they leave the world's corridor ground and the rest clamp their samples again. An older
// editor's ground that holds more than its corridors give refuses until `on_top` says keep or drop: it may be a bed never applied anew.
bool removal_edit(Session& s, const std::vector<scene::LocalId>& ids, bool subtree, const std::string& on_top, TerrainSubject& at, terrain::StrokeEdit& edit, bool& any, std::string& error) {
    any = false;
    std::vector<std::uint64_t> gone;
    std::string world;
    std::vector<scene::LocalId> walk = ids;
    while (!walk.empty()) {
        const scene::LocalId id = walk.back();
        walk.pop_back();
        const scene::Entity* e = s.active()->doc->find(id);
        if (e == nullptr) continue;
        if (subtree) walk.insert(walk.end(), e->children.begin(), e->children.end());
        const Value* c = component(*e, "SplineCorridor");
        const Value* w = c != nullptr ? c->find("world") : nullptr;
        if (w == nullptr || w->type() != Type::String || w->as_string().empty()) continue;
        if (!terrain_subject(s, at, error) || at.world->name != w->as_string()) {
            error = "the corridor of " + id.str() + " holds the ground of the world '" + w->as_string() + "', which is not open: open it to give the ground back";
            return false;
        }
        gone.push_back(e->stable);
        world = w->as_string();
    }
    if (gone.empty()) return true;
    any = true;
    terrain::FileDiff file;
    sp::CorridorGround ground;
    if (!load_ground(at, file, ground, error)) return false;
    std::uint32_t r[4] = {~0u, ~0u, 0, 0};
    for (const sp::CorridorGround::Corridor& c : ground.corridors) if (std::find(gone.begin(), gone.end(), c.stable) != gone.end()) unite(r, c.rect);
    if (r[0] > r[2]) return true;
    // also a corridor between two that go: its ground is built again with theirs
    bool adopted = false;
    sp::OlderStrokes strokes;
    if (!adopt_ground(s, at, r, ground, adopted, strokes, error)) { if (gone.size() > 1) error += ". One corridor at a time asks only for those it meets"; return false; }
    std::string top = on_top;
    if (strokes.all() > 0 && top.empty() && !ask_strokes(s, at, strokes.all(), top)) { error = strokes_question(strokes.all(), "spline.corridor.restore with"); return false; }
    sp::StrokeDrop drop;
    std::erase_if(ground.corridors, [&](const sp::CorridorGround::Corridor& c) { return std::find(gone.begin(), gone.end(), c.stable) != gone.end(); });
    std::vector<std::unique_ptr<sp::Curve>> curves;
    std::vector<sp::CorridorRun> runs;
    std::size_t none = 0;
    if (!runs_for(s, ground, r, 0, nullptr, curves, runs, none, error)) return false;
    sp::BedPlants plants;
    if (!sp::prepare_corridor_ground(at.directory, at.doc().terrain(), at.doc().grid(), r, runs, ground, edit, error, at.root.get(), top == "drop" ? &drop : nullptr, &plants) || (!at.doc().vegetation_table().empty() && !plants_step(at.directory, at.doc().terrain(), at.doc().grid(), at.root.get(), ground, r, plants, edit, error))) return false;
    finish_ground(ground, std::move(file), edit);
    if (adopted) say_adopted(s, at, strokes.on_top - std::min(strokes.on_top, drop.dropped));
    return true;
}

// The ground of a corridor whose entity went with its document: what its bed left is no stroke, the ground below comes back.
CommandResult restore_lost(Session& s, const std::string& lost) {
    TerrainSubject at;
    terrain::StrokeEdit edit;
    terrain::FileDiff file;
    sp::CorridorGround ground;
    std::string error;
    if (!terrain_subject(s, at, error) || !load_ground(at, file, ground, error)) return CommandResult::fail(error);
    const auto mine = std::find_if(ground.corridors.begin(), ground.corridors.end(), [&](const sp::CorridorGround::Corridor& c) { return hex16(c.stable) == lost; });
    if (mine == ground.corridors.end()) return CommandResult::fail("lost: the ground of " + at.world->name + " holds no corridor " + lost);
    const std::uint64_t stable = mine->stable;
    for (const auto& d : s.documents())
        for (const scene::LocalId e : d->doc->all()) if (d->doc->find(e)->stable == stable) return CommandResult::fail("lost: the corridor " + lost + " is " + e.str() + " in " + d->name + ": pass its id");
    const std::uint32_t r[4] = {mine->rect[0], mine->rect[1], mine->rect[2], mine->rect[3]};
    const bool unread = !mine->adopted;
    bool adopted = false;
    sp::OlderStrokes strokes;
    if (!adopt_ground(s, at, r, ground, adopted, strokes, error, stable)) return CommandResult::fail(error);
    std::erase_if(ground.corridors, [&](const sp::CorridorGround::Corridor& c) { return c.stable == stable; });
    std::vector<std::unique_ptr<sp::Curve>> curves;
    std::vector<sp::CorridorRun> runs;
    std::size_t none = 0;
    sp::StrokeDrop drop;
    sp::BedPlants plants;
    if (!runs_for(s, ground, r, 0, nullptr, curves, runs, none, error) ||
        !sp::prepare_corridor_ground(at.directory, at.doc().terrain(), at.doc().grid(), r, runs, ground, edit, error, at.root.get(), unread ? &drop : nullptr, &plants) ||
        (!at.doc().vegetation_table().empty() && !plants_step(at.directory, at.doc().terrain(), at.doc().grid(), at.root.get(), ground, r, plants, edit, error))) return CommandResult::fail(error);
    finish_ground(ground, std::move(file), edit);
    CommandResult done = apply_terrain_edit(s, at, std::move(edit), {}, Object{{"lost", Value(lost)}, {"taken", Value(static_cast<std::int64_t>(drop.dropped))}});
    if (done.ok && drop.dropped > 0)
        s.log(core::Severity::Warning, "editor", "the ground below the corridor " + lost + " is back on " + samples_text(drop.dropped) + ": its bed went, and with it every brush stroke made on that bed, which an older editor's file does not tell apart. Undo brings both back");
    if (done.ok && adopted) say_adopted(s, at, strokes.on_top - std::min(strokes.on_top, drop.dropped));
    return done;
}

CommandResult corridor_restore(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("spline.corridor.restore writes terrain files: stop play first");
    if (const std::string lost = a.str("lost"); !lost.empty()) return restore_lost(s, lost);
    const scene::LocalId id = id_arg(s, a);
    if (s.active()->doc->find(id) == nullptr) return CommandResult::fail("no entity " + id.str());
    TerrainSubject at;
    terrain::StrokeEdit edit;
    bool any = false;
    std::string error;
    const std::string on_top = lower(a.str("strokes"));
    if (!on_top.empty() && on_top != "keep" && on_top != "drop") return CommandResult::fail("strokes: keep or drop, not '" + a.str("strokes") + "'");
    if (!removal_edit(s, {id}, false, on_top, at, edit, any, error)) return CommandResult::fail(error);
    if (!any) return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"changed", Value(std::int64_t{0})}, {"tiles", Value(Array{})}}));
    return apply_terrain_edit(s, at, std::move(edit), {scene::cmd_set_property(id, "SplineCorridor", "world", Value(std::string()))}, Object{{"id", Value(id.str())}});
}

CommandResult spline_info(Session& s, const CommandArgs& a) {
    Subject sub;
    std::string error;
    if (!subject_of(s, a, sub, error)) return CommandResult::fail(error);
    const scene::Document& d = *s.active()->doc;
    const sp::Curve curve = curve_of(sub.spline);
    Object o{{"id", Value(sub.id.str())}, {"name", Value(sub.entity->name)}};
    Object spline{{"points", whole(sub.spline.points.size())}, {"closed", Value(sub.spline.closed)}, {"tension", Value(static_cast<double>(sub.spline.tension))},
                  {"segments", whole(curve.segment_count())}, {"length", Value(curve.length())}};
    {
        const scene::Mat4 world = prefab_world_matrix(s, d, sub.id);
        std::vector<sp::Vec3d> points;
        for (const sp::Vec3& p : sub.spline.points) points.push_back(world_point(world, p));
        spline.emplace_back("world_length", Value(sp::Curve::build(points, sub.spline.closed, static_cast<double>(sub.spline.tension), sub.spline.samples_per_segment).length()));
    }
    o.emplace_back("spline", Value(std::move(spline)));
    sp::EntityComponents ec;
    ec.spline = &sub.spline;
    sp::SplineSweep sweep;
    sp::SplineArray array;
    sp::SplineCorridor corridor;
    sp::SplineFollower follower;
    if (read_component(*sub.entity, "SplineSweep", sweep)) {
        ec.sweep = &sweep;
        const sp::SweepParams params = sp::sweep_params(sweep);
        Object so{{"colliders", Value(sweep.colliders == sp::SweepColliders::Static ? "Static" : "None")}, {"step", Value(static_cast<double>(sweep.step))}, {"widths", widths_value(sweep)}, {"rolls", rolls_value(sweep)}};
        if (sp::validate_sweep(curve, params).empty()) {
            const sp::SweepMesh mesh = sp::sweep_mesh(curve, params);
            so.emplace_back("rings", whole(mesh.ring_count));
            so.emplace_back("vertices", whole(mesh.positions.size()));
            so.emplace_back("triangles", whole(mesh.indices.size() / 3));
            so.emplace_back("hash", Value(hex16(mesh.hash())));
        }
        o.emplace_back("sweep", Value(std::move(so)));
    }
    if (read_component(*sub.entity, "SplineArray", array)) {
        ec.array = &array;
        const sp::ArrayParams params = sp::array_params(array);
        Object ao{{"prefab", Value(std::string(schema::intern_text(array.prefab)))}};
        const std::vector<sp::Validation> array_issues = sp::validate_array(curve, params);
        if (std::all_of(array_issues.begin(), array_issues.end(), is_warning)) {
            const std::vector<sp::Placement> placements = sp::array_placements(curve, params);
            ao.emplace_back("placements", whole(placements.size()));
            std::vector<double> at;
            for (const sp::Placement& p : placements) at.push_back(p.distance);
            ao.emplace_back("distances", number_array(at));
        }
        std::uint64_t modules = 0;
        for (const scene::LocalId c : sub.entity->children) if (const scene::Entity* ce = d.find(c); ce != nullptr && is_module(*ce)) ++modules;
        ao.emplace_back("modules", whole(modules));
        o.emplace_back("array", Value(std::move(ao)));
    }
    if (read_component(*sub.entity, "SplineCorridor", corridor)) {
        ec.corridor = &corridor;
        o.emplace_back("corridor", Value(Object{{"width", Value(static_cast<double>(corridor.width))}, {"shoulder", Value(static_cast<double>(corridor.shoulder))}, {"samples", whole(sp::corridor_centreline(curve, corridor, ec.sweep).size())}}));
    }
    if (sp::SplineMouth mouth; read_component(*sub.entity, "SplineMouth", mouth)) {
        const Found into = receiver_of(s, d, mouth);
        const char* kind = mouth.kind == sp::MouthKind::Sea ? "Sea" : mouth.kind == sp::MouthKind::Lake ? "Lake" : "River";
        o.emplace_back("mouth", Value(Object{{"into", Value(into.entity != nullptr ? into.entity->name : std::string())}, {"found", Value(into.entity != nullptr)}, {"kind", Value(kind)}, {"level", Value(mouth.level)},
                                             {"end", number_array({mouth.end.x, mouth.end.y, mouth.end.z})}}));
    }
    if (read_component(*sub.entity, "SplineFollower", follower)) {
        ec.follower = &follower;
        const Value* target = component(*sub.entity, "SplineFollower")->find("spline");
        const scene::Entity* te = target != nullptr && target->type() == Type::String && !target->as_string().empty() ? d.find(scene::LocalId::parse(target->as_string())) : nullptr;
        ec.follower_target = te != nullptr && component(*te, "Spline") != nullptr;
        o.emplace_back("follower", Value(Object{{"spline", target != nullptr ? *target : Value(std::string())}, {"speed", Value(static_cast<double>(follower.speed))}, {"target_found", Value(ec.follower_target)}}));
    }
    const Value* collider = component(*sub.entity, "Collider");
    const Value* shape = collider != nullptr ? collider->find("shape") : nullptr;
    ec.mesh_collider = shape != nullptr && shape->type() == Type::String && shape->as_string() == "Mesh";
    std::vector<sp::Validation> found = sp::validate_components(ec);
    if (TerrainSubject at; ec.corridor != nullptr && !(corridor.world == schema::StringId{}) && terrain_subject(s, at, error) && !known_layers(at, corridor, error)) found.push_back({"corridor-layer", "SplineCorridor: " + error});
    o.emplace_back("validations", validations_value(found));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kAdd[] = {{"name", "string", "entity name (Spline)", false}, {"points", "array", "[[x, y, z], ...] in the entity's space (default: two points 10 m apart)", false},
                                 {"closed", "bool", "wraps the last point to the first", false}, {"tension", "number", "0 to 1, 0.5 (default) is Catmull-Rom", false},
                                 {"samples_per_segment", "number", "arc-length table density, 4 to 512 (default 32)", false}, {"position", "array", "[x, y, z] of the new entity", false},
                                 {"parent", "string", "parent local id", false}, {"entity", "string", "an existing entity to give the Spline to instead of creating one", false},
                                 {"id", "string", "the new entity's local id (assigned when absent; the command log records it)", false}, {"stable", "string", "its stable id (16 hex digits)", false}};
constexpr CommandParam kCorridorPreset[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"preset", "string", "mountain-stream (steep, with drops into pools where the river falls), swamp-stream (wide, flat, winding) or beach-mouth (opens and runs shallow towards its end)", true},
                                            {"terrain", "bool", "true builds the ground of the open world in the same step; default false sets the numbers only", false},
                                            {"width", "number", "metres of the bed; default: 0, the width of the SplineSweep, or the preset's own without one", false},
                                            {"strokes", "string", "terrain: keep or drop, as in spline.corridor.apply", false}};
constexpr CommandParam kMouth[] = {{"id", "string", "the river's spline entity (default: the primary)", false},
                                   {"into", "string", "the water it ends in: a river, lake or ocean by local id or 16-digit stable id; empty: the nearest river or lake within 50 m of the end, else the ocean; none takes the mouth away", false}};
constexpr CommandParam kPointAdd[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"position", "array", "[x, y, z] in the entity's space", false},
                                      {"distance", "number", "instead of position: metres along the curve; the point lands on the curve there", false}, {"index", "number", "insert before this point (default: at the end)", false},
                                      {"width", "number", "the sweep's width at the new point in metres (default: the width the sweep had there)", false}};
constexpr CommandParam kPointMove[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"index", "number", "the control point", false},
                                       {"indices", "array", "several control points instead of index, one undo step", false},
                                       {"position", "array", "[x, y, z] in the entity's space (one point)", false}, {"positions", "array", "[[x, y, z], ...]: one per index, in the order of indices", false},
                                       {"delta", "array", "[x, y, z] added to every point", false}, {"merge", "bool", "a drag: false for its first update, true for the ones after, which join it in one undo step", false}};
constexpr CommandParam kPointWidth[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"index", "number", "the control point", false}, {"indices", "array", "several control points instead of index", false},
                                        {"width", "number", "the sweep's width there in metres; the first one set gives every other point the profile's width", true},
                                        {"merge", "bool", "a drag: false for its first update, true for the ones after, which join it in one undo step", false}};
constexpr CommandParam kPointRoll[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"index", "number", "the control point", false}, {"indices", "array", "several control points instead of index", false},
                                       {"roll", "number", "degrees from -180 to 180 the section turns about the tangent there, right side up; the first one set gives every other point 0", true},
                                       {"merge", "bool", "a drag: false for its first update, true for the ones after, which join it in one undo step", false}};
constexpr CommandParam kFallPoint[] = {{"id", "string", "the river (default: the primary)", false}, {"index", "number", "the control point", false}, {"indices", "array", "several control points instead of index", false},
                                       {"water", "number", "0 to 4: the gain on the water that goes over an edge there; the first one set gives every other point 1", false},
                                       {"strands", "number", "0 a closed sheet to 1 threads; the first one set gives every other point 0.5", false},
                                       {"merge", "bool", "a drag: false for its first update, true for the ones after, which join it in one undo step", false}};
constexpr CommandParam kPointRemove[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"index", "number", "the control point", false}, {"indices", "array", "several control points instead of index, one undo step", false}};
constexpr CommandParam kSweep[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"preset", "string", "road, river, pipe or rail", false},
                                   {"profile", "array", "[[x, y], ...] in the frame's right and up plane (instead of a preset)", false}, {"profile_closed", "bool", "closes the profile into a tube", false},
                                   {"step", "number", "metres between rings (default 1)", false}, {"u_scale", "number", "metres per UV unit across the profile", false},
                                   {"v_scale", "number", "metres per UV unit downstream: V is metres over this", false}, {"start", "number", "arc window start in metres", false},
                                   {"end", "number", "arc window end in metres (0: to the end)", false}, {"material", "string", "material path relative to assets/ or a 16-digit hex id", false},
                                   {"colliders", "string", "None or Static (adds a Mesh collider when the entity has none)", false}, {"crease_angle", "number", "degrees; sharper corners are faceted", false},
                                   {"caps", "bool", "flat end caps on a closed profile", false}, {"layers", "number", "rendering layer mask", false}, {"cast_shadows", "bool", "", false},
                                   {"widths", "array", "metres per control point, one per point, linear in arc length between them; [] clears them", false},
                                   {"rolls", "array", "degrees per control point the section turns about the tangent, right side up, linear in arc length; [] clears them", false}};
constexpr CommandParam kArray[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"mesh", "string", "model path relative to assets/ (its first mesh) or a 16-digit hex id", false},
                                   {"mesh_name", "string", "the mesh of the model to repeat (default: its first)", false}, {"material", "string", "material path or hex id", false},
                                   {"placement", "string", "Interval (default), Count or Positions", false}, {"interval", "number", "metres between modules", false}, {"count", "number", "Count: exactly this many", false},
                                   {"positions", "array", "arc lengths in metres (Positions)", false}, {"start", "number", "arc window start", false}, {"end", "number", "arc window end (0: to the end)", false},
                                   {"offset", "array", "[x, y, z] in frame space: x right, y up, z along", false}, {"align", "string", "Frame (default) or Upright", false},
                                   {"anchor", "string", "Count: Between (default), Inclusive or Start", false}, {"min_spacing", "number", "Count: lower edge of the plausible band", false},
                                   {"max_spacing", "number", "Count: upper edge of the plausible band", false}, {"prefab", "string", "prefabs/<name> (or <name>): modules that are entities, named Module <n>; '' for drawn modules", false},
                                   {"layers", "number", "rendering layer mask", false}, {"cast_shadows", "bool", "", false}};
constexpr CommandParam kCorridor[] = {{"terrain", "bool", "true writes the active world chunk sculpt layer; default false uses heightmaps", false}, {"arc", "array", "terrain: [from, to] metres along the curve in the world: only the samples of this stretch's band are built again (what an edit of the spline tool changed)", false}, {"restore", "array", "with arc: [x0, z0, x1, z1] world metres built again too (the old band of the changed stretch, where the original ground comes back)", false}, {"id", "string", "the spline entity (default: the primary)", false}, {"strokes", "string", "terrain: keep (default) leaves the brush strokes made in the band on top of the corridor, drop takes them away where the ground is built again", false}, {"heightmaps", "array", "[{path, origin: [x, z], spacing, height_scale (256), height_offset (0)}]: 16-bit PNGs, paths relative to assets/; used when terrain is false", false},
                                      {"width", "number", "bed width in metres", false}, {"shoulder", "number", "metres each side of the bed", false}, {"mode", "string", "Flatten (default), Carve or Raise", false},
                                      {"shape", "string", "Smooth (default), Linear or Sharp", false}, {"depth", "number", "metres below (Carve) or above (Raise) the curve", false},
                                      {"side_slope", "number", "metres of rise per metre out from the bed", false}, {"softness", "number", "terrain: metres over which the bed's edge and the crest of the cut are rounded (0)", false}, {"noise", "number", "terrain: metres the edges wander beside the drawn line (0)", false}, {"noise_scale", "number", "metres from one bulge of the edge to the next (6)", false}, {"step", "number", "metres between centreline samples", false},
                                      {"start", "number", "arc window start", false}, {"end", "number", "arc window end (0: to the end)", false},
                                      {"widths", "array", "[metres, ...] of the bed, one per control point; [] for none (width 0 and no widths: the SplineSweep's width)", false}, {"depths", "array", "[metres, ...], one per control point; [] for none", false},
                                      {"shoulders", "array", "[metres, ...], one per control point; [] for none", false}, {"side_slopes", "array", "[rise per metre, ...], one per control point; [] for none", false},
                                      {"bowls", "array", "[0 flat to 1 round, ...], one per control point; [] for none", false}, {"leans", "array", "[-1 left to 1 right, ...]: where a round bed is deepest; [] for none", false},
                                      {"drops", "array", "[0 or 1, ...]: 1 is a sudden drop halfway to the next point; [] for none", false},
                                      {"bed_layer", "string", "terrain: the world's layer laid over the bed; empty: the ground keeps its own", false}, {"shoulder_layer", "string", "terrain: the layer of the strip beside the bed", false}, {"bank_layer", "string", "terrain: the layer from there to where the cut meets the ground", false},
                                      {"shoulder_strip", "number", "metres of the strip beside the bed (1)", false}, {"bed_blend", "number", "metres over which the bed's layer goes over (1)", false}, {"shoulder_blend", "number", "metres over which the strip's layer goes over (1)", false}, {"bank_blend", "number", "metres before the crest over which the bank's layer goes over (2)", false},
                                      {"bed_layers", "array", "[name, ...], one per control point; [] for none", false}, {"shoulder_layers", "array", "[name, ...], one per control point; [] for none", false}, {"bank_layers", "array", "[name, ...], one per control point; [] for none", false},
                                      {"bed_blends", "array", "[metres, ...], one per control point; [] for none", false}, {"shoulder_blends", "array", "[metres, ...], one per control point; [] for none", false}, {"bank_blends", "array", "[metres, ...], one per control point; [] for none", false},
                                      {"clear_plants", "bool", "terrain: no vegetation cells in the bed and under its water; they come back when the corridor moves away", false}};
constexpr CommandParam kCorridorPoint[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"index", "number", "the control point", false}, {"indices", "array", "[i, ...]: several at once", false},
                                           {"width", "number", "full width of the bed there in metres", false}, {"depth", "number", "metres below (Carve) or above (Raise) the curve there", false}, {"shoulder", "number", "metres on each side of the bed there", false},
                                           {"side_slope", "number", "metres of rise per metre out from the bed there", false}, {"bowl", "number", "0 a flat bed, 1 a round one", false}, {"lean", "number", "where a round bed is deepest: -1 left, 0 middle, 1 right", false},
                                           {"drop", "number", "1: a sudden drop halfway to the next point with a level bed on both sides, 0: a slope", false},
                                           {"bed_layer", "string", "the terrain layer over the bed there, empty for none; it goes over into the next point's", false}, {"shoulder_layer", "string", "the layer beside the bed there", false}, {"bank_layer", "string", "the layer of the bank there", false},
                                           {"bed_blend", "number", "metres over which the bed's layer goes over there", false}, {"shoulder_blend", "number", "metres of the strip's layer there", false}, {"bank_blend", "number", "metres of the bank's layer there", false}, {"merge", "bool", "a drag's update: false starts its undo step, true joins it", false}};
constexpr CommandParam kRestore[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"strokes", "string", "keep leaves the brush strokes made in the band on the ground given back, drop takes them away; asked for only where an older editor's ground does not tell them from a bed", false},
                                     {"lost", "string", "the stable id of a corridor of the open world whose document is gone for good: its ground comes back without it. Where an older editor made it, brush strokes on its bed go too, and `taken` counts the samples of both", false}};
constexpr CommandParam kInfo[] = {{"id", "string", "the spline entity (default: the primary)", false}};
}  // namespace

CommandResult remove_with_corridors(Session& s, const std::vector<scene::LocalId>& ids, bool subtree, std::vector<scene::Command> commands, bool& handled) {
    handled = false;
    TerrainSubject at;
    terrain::StrokeEdit edit;
    bool any = false;
    std::string error;
    if (!removal_edit(s, ids, subtree, std::string(), at, edit, any, error)) { handled = true; return CommandResult::fail(error); }
    if (!any) return CommandResult::success(Value());
    handled = true;
    return apply_terrain_edit(s, at, std::move(edit), std::move(commands), Object{});
}

bool remap_corridors(const TerrainSubject& at, std::span<const std::uint32_t> remap, int removed, terrain::StrokeEdit& edit, std::string& error) {
    terrain::FileDiff file;
    sp::CorridorGround ground;
    if (!load_ground(at, file, ground, error)) return false;
    if (ground.quads.empty()) return true;
    for (const sp::CorridorGround::Quad& q : ground.quads)
        for (const terrain::QuadLayers& l : {q.below, q.own})
            if (removed >= 0 && (l.first == removed || ((l.blend >> 8) != 0 && (l.blend & 0xFF) == removed))) {
                error = "the ground under the corridors holds this layer: a corridor that moves away would bring it back";
                return false;
            }
    sp::remap_corridor_layers(ground, remap);
    finish_ground(ground, std::move(file), edit);
    return true;
}
static bool rename_layers(sp::SplineCorridor& corridor, schema::StringId was, schema::StringId now) {
    bool any = false;
    const auto turn = [&](schema::StringId& name) { if (name == was) { name = now; any = true; } };
    for (const CorridorLayers& l : kCorridorLayers) { turn(corridor.*l.everywhere); for (schema::StringId& name : corridor.*l.field) turn(name); }
    return any;
}
std::vector<scene::Command> rename_corridor_layer(const scene::Document& doc, std::string_view from, std::string_view to) {
    std::vector<scene::Command> out;
    const schema::StringId was = schema::intern(from), now = schema::intern(to);
    for (const scene::LocalId id : doc.all()) {
        sp::SplineCorridor corridor;
        if (!read_component(*doc.find(id), "SplineCorridor", corridor)) continue;
        if (rename_layers(corridor, was, now)) out.push_back(scene::cmd_set_component(id, "SplineCorridor", component_value("SplineCorridor", corridor)));
    }
    return out;
}

void rename_corridor_layer_elsewhere(Session& s, const TerrainSubject& at, std::string_view from, std::string_view to, const Session::EditMark& began) {
    std::vector<std::string> others;
    if (s.world_editing() != nullptr) for (const auto& d : s.documents()) if (d.get() != s.active()) others.push_back(d->name);
    for (const std::string& name : others) {
        std::vector<scene::Command> batch = rename_corridor_layer(*s.document(name)->doc, from, to);
        if (batch.empty()) continue;
        const InDocument there(s, name);
        if (const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), false); r.ok) s.join_own(began);
        else s.log(core::Severity::Warning, "editor", "the corridors of " + name + " still name the layer " + std::string(from) + ": " + r.reason);
    }
    // the layer is the same one under its new name, so no ground is built again for it; what else changed is still to follow
    for (HeldCorridor& h : follow_state(s).held)
        if (rename_layers(h.corridor, schema::intern(from), schema::intern(to))) h.corridor_text = core::json::write(component_value("SplineCorridor", h.corridor));
    terrain::FileDiff file;
    sp::CorridorGround ground;
    std::string error;
    if (!load_ground(at, file, ground, error)) return;  // the ground's own commands say why
    const auto closed = std::count_if(ground.corridors.begin(), ground.corridors.end(), [&](const sp::CorridorGround::Corridor& c) { return find_stable(s, c.stable).entity == nullptr; });
    if (closed == 0) return;
    s.log(core::Severity::Warning, "editor", (closed == 1 ? "1 corridor of " : std::to_string(closed) + " corridors of ") + at.world->name + (closed == 1 ? " is" : " are") + " in no open document: one that lays the layer " + std::string(from) +
          " keeps that name, and its ground loses the layer when it is built again. Open its chunk and set the layer to " + std::string(to));
}

void corridor_follow_end(Session& s) {
    FollowState& st = follow_state(s);
    if (!st.live) return;
    const WindowScope window(s);
    st.live = false;
    st.ms = -1;
    st.ground.reset();
    for (int i = 0; i < 4; ++i) st.touched[i] = i < 2 ? ~0u : 0u;
    if (st.looked) { follow_mouths(s); follow_changes(s, false, s.frame_loop); }
    if (!st.carving) show_the_files(s);
}
void corridor_follow_finish(Session& s) {
    while (follow_state(s).carving && s.background_running(kCarveJob)) s.finish_background_job(kCarveJob);
}
double corridor_follow_ms(Session& s) { return follow_state(s).ms; }

bool corridor_originals(Session& s, std::span<const double> xz, std::vector<double>& y, std::vector<std::uint8_t>& has) {
    y.assign(xz.size() / 2, 0);
    has.assign(xz.size() / 2, 0);
    TerrainSubject at;
    terrain::FileDiff file;
    sp::CorridorGround ground;
    std::string error;
    if (!terrain_subject(s, at, error) || !load_ground(at, file, ground, error) || ground.samples.empty()) return true;
    const scene::WorldGrid& g = at.doc().grid();
    const std::uint32_t samples = at.doc().terrain().samples;
    const double spacing = static_cast<double>(static_cast<float>(g.cell) / static_cast<float>(samples - 1));
    const auto original = [&](std::uint32_t x, std::uint32_t z, float& h) {
        const auto it = std::lower_bound(ground.samples.begin(), ground.samples.end(), sp::CorridorGround::Sample{x, z, 0}, [](const sp::CorridorGround::Sample& a, const sp::CorridorGround::Sample& b) { return a.z != b.z ? a.z < b.z : a.x < b.x; });
        if (it == ground.samples.end() || it->x != x || it->z != z) return false;
        h = it->height;
        return true;
    };
    for (std::size_t i = 0; i + 1 < xz.size(); i += 2) {
        const double fx = (xz[i] - g.origin_x) / spacing, fz = (xz[i + 1] - g.origin_z) / spacing;
        if (!(fx >= 0) || !(fz >= 0) || fx >= static_cast<double>(g.count_x * (samples - 1)) || fz >= static_cast<double>(g.count_z * (samples - 1))) continue;
        const std::uint32_t x0 = static_cast<std::uint32_t>(fx), z0 = static_cast<std::uint32_t>(fz);
        float h[4];
        bool any = false;
        for (int k = 0; k < 4; ++k) any = original(x0 + static_cast<std::uint32_t>(k & 1), z0 + static_cast<std::uint32_t>(k >> 1), h[k]) || any;
        if (!any) continue;
        // corners the corridors never changed are the ground as it stands
        terrain::Stamp cell;
        if (!terrain::read_region(at.directory, at.doc().terrain(), g, {x0, z0, 2, 2}, cell, error, at.root.get())) continue;
        for (int k = 0; k < 4; ++k) if (float o = 0; !original(x0 + static_cast<std::uint32_t>(k & 1), z0 + static_cast<std::uint32_t>(k >> 1), o)) h[k] = cell.heights[static_cast<std::size_t>(k >> 1) * 2 + static_cast<std::size_t>(k & 1)];
        const double u = fx - static_cast<double>(x0), v = fz - static_cast<double>(z0);
        y[i / 2] = (static_cast<double>(h[0]) * (1 - u) + static_cast<double>(h[1]) * u) * (1 - v) + (static_cast<double>(h[2]) * (1 - u) + static_cast<double>(h[3]) * u) * v;
        has[i / 2] = 1;
    }
    return true;
}

void link_spline_tool() noexcept;  // spline_tool.cpp: tool.spline, spline.point.select, spline.point.drop, spline.drag
void link_spline_editor_commands() noexcept { sp::link_spline_components(); link_spline_tool(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("spline.add", "Add Spline", "Entity", "", "creates an entity with a Spline through the given points (or gives an existing entity one) (manual 36)", kAdd, &spline_add, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.point.add", "Add Spline Point", "Entity", "", "inserts a control point at a position or on the curve at a distance", kPointAdd, &point_add, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.point.move", "Move Spline Point", "Entity", "", "moves control points to positions or by a delta; a drag merges its updates into one undo step", kPointMove, &point_move, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.point.width", "Set Spline Point Width", "Entity", "", "sets the sweep's width at control points; the profile's x is scaled to it, linear in arc length between points", kPointWidth, &point_width, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.point.roll", "Set Spline Point Roll", "Entity", "", "sets the sweep's roll at control points: the section turns about the tangent, linear in arc length between points", kPointRoll, &point_roll, true, true, true, None);
JAGE_EDITOR_COMMAND("water.fall.point", "Set Waterfall at Points", "Water", "", "sets how much water goes over the edges of a river at control points and how far it breaks into strands (manual 37)", kFallPoint, &fall_point, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.point.remove", "Remove Spline Point", "Entity", "", "removes control points and their widths, rolls, corridor and waterfall values in one undo step; a spline keeps at least two (a closed one three)", kPointRemove, &point_remove, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.sweep", "Sweep Spline", "Entity", "", "gives the spline a SplineSweep: a preset (road, river, pipe, rail) or an explicit profile extruded on rotation-minimising frames", kSweep, &spline_sweep, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.array", "Array Along Spline", "Entity", "", "gives the spline a SplineArray of a mesh at an interval, an exact count or surveyed positions; a prefab spawns the modules as entities", kArray, &spline_array, true, true, true, None);
JAGE_EDITOR_SESSION_HOOK(.name = "corridors", .tick = &follow_tick, .project_closing = &forget_corridors, .before_edit = &before_any_edit, .after_edit = &after_any_edit);
JAGE_EDITOR_COMMAND("spline.corridor.apply", "Apply Spline Corridor", "Entity", "", "clamps chunk terrain (terrain=true) or 16-bit PNG heightmaps to the spline and lays ground layers over bed, shoulder and bank; one undo restores files and settings", kCorridor, &corridor_apply, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.corridor.point", "Set Spline Corridor at Points", "Entity", "", "sets the bed's width, depth, shoulder, side slope, cross section, a sudden drop or the ground layers at control points; ground the corridor holds follows in the same undo step", kCorridorPoint, &corridor_point, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.corridor.preset", "Set Spline Corridor Preset", "Entity", "", "gives the river's bed the sections and the ground layers of a mountain stream, a swamp stream or a beach mouth, varying along it; one undo step", kCorridorPreset, &corridor_preset, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.mouth", "End River in Water", "Entity", "", "ends the spline on the edge of another river, a lake or the sea at its water height, and keeps it there when either moves; one undo step", kMouth, &spline_mouth, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.corridor.restore", "Restore Spline Corridor Ground", "Entity", "", "gives the ground the spline's corridor replaced back to the terrain (the world's other corridors clamp it again), one undo step", kRestore, &corridor_restore, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.info", "Spline Info", "Entity", "", "the spline's points, length, sweep and array results, corridor and follower, and the named validations of its components", kInfo, &spline_info, true, true, false, None);
