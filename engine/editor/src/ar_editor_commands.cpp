// AR route stations in the editor (manual 40, "Track and stations"): undoable station edits and the route's gizmo list.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "jage/ar/route.hpp"
#include "jage/ar/track.hpp"
#include "ar_gizmos.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/spline/spline.hpp"

namespace jage::editor {

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value vec(spline::Vec3d p) { return Value(Array{Value(p.x), Value(p.y), Value(p.z)}); }
std::string hex16(std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); return buf; }
bool finite_arg(const CommandArgs& a, const char* key) { return a.get(key) == nullptr || (a.get(key)->is_number() && std::isfinite(a.get(key)->as_double())); }
double number(const Value* v, double fallback) { return v != nullptr && v->is_number() ? v->as_double() : fallback; }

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
template <class T> Value component_value(std::string_view type, const T& c) { return schema::to_json(*schema::find_type(type), &c, scene::scene_ref_codec()); }

scene::LocalId id_of(Session& s, const CommandArgs& a, const char* key) {
    const std::string v = a.str(key);
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}

CommandResult commit(Session& s, scene::LocalId id, std::vector<scene::Command> batch, Object extra) {
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), false);
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o = std::move(extra);
    o.emplace(o.begin(), "id", Value(id.str()));
    o.emplace_back("edits", whole(s.edit_count()));
    return CommandResult::success(Value(std::move(o)));
}

// The route a command means: the named ArRoute entity, or the document's first.
bool route_of(Session& s, const CommandArgs& a, const char* key, scene::LocalId& out, std::string& error) {
    const scene::Document& d = *s.active()->doc;
    if (!a.str(key).empty()) {
        out = scene::LocalId::parse(a.str(key));
        const scene::Entity* e = d.find(out);
        if (e == nullptr || component(*e, "ArRoute") == nullptr) { error = "entity " + a.str(key) + " has no ArRoute"; return false; }
        return true;
    }
    for (const scene::LocalId id : d.all())
        if (const scene::Entity* e = d.find(id); e != nullptr && component(*e, "ArRoute") != nullptr) { out = id; return true; }
    error = "the scene has no ArRoute entity";
    return false;
}

// The track of a route as the gizmos draw it; false without one.
bool track_of(Session& s, const scene::Document& d, scene::LocalId route, ArTrackView& out) {
    const scene::Entity* r = d.find(route);
    const Value* c = r != nullptr ? component(*r, "ArRoute") : nullptr;
    const Value* t = c != nullptr ? c->find("track") : nullptr;
    if (t == nullptr || t->type() != Type::String || t->as_string().empty()) return false;
    return ar_track_view(s, d, route, scene::LocalId::parse(t->as_string()), out);
}

Value station_value(const scene::Document& d, scene::LocalId id, const ArTrackView* track) {
    const scene::Entity* e = d.find(id);
    ar::RouteStation st;
    (void)read_component(*e, "RouteStation", st);
    Object o{{"id", Value(id.str())}, {"name", Value(e->name)}, {"start", Value(static_cast<double>(st.start))}, {"length", Value(static_cast<double>(st.length))},
             {"late_m", Value(static_cast<double>(st.late_m))}, {"rearm_m", Value(static_cast<double>(st.rearm_m))}};
    const Value* c = component(*e, "RouteStation");
    if (const Value* target = c->find("target"); target != nullptr && target->type() == Type::String && !target->as_string().empty()) o.emplace_back("target", *target);
    if (const Value* trigger = c->find("trigger"); trigger != nullptr && trigger->type() == Type::String && !trigger->as_string().empty()) o.emplace_back("trigger", *trigger);
    if (track != nullptr) {
        o.emplace_back("at", vec(track->point(static_cast<double>(st.start))));
        o.emplace_back("on_track", Value(static_cast<double>(st.start) <= track->length || track->closed));
    }
    return Value(std::move(o));
}

constexpr float kMaxStart = 1e6f;

// ---- ar.station.add ----------------------------------------------------------------------------------------------------------

CommandResult station_add(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    std::string error;
    scene::LocalId route;
    if (!route_of(s, a, "route", route, error)) return CommandResult::fail(error);
    for (const char* k : {"start", "length", "late_m", "rearm_m"})
        if (!finite_arg(a, k)) return CommandResult::fail(std::string(k) + " is a number of metres");
    if (a.get("start") == nullptr) return CommandResult::fail("start: metres along the track");
    ar::RouteStation st;
    st.start = static_cast<float>(std::clamp(a.num("start"), 0.0, static_cast<double>(kMaxStart)));
    if (a.get("length") != nullptr) st.length = static_cast<float>(std::clamp(a.num("length"), 0.0, static_cast<double>(kMaxStart)));
    if (a.get("late_m") != nullptr) st.late_m = static_cast<float>(std::clamp(a.num("late_m"), 0.0, static_cast<double>(kMaxStart)));
    if (a.get("rearm_m") != nullptr) st.rearm_m = static_cast<float>(std::clamp(a.num("rearm_m"), -1.0, static_cast<double>(kMaxStart)));
    ArTrackView track;
    const bool has_track = track_of(s, d, route, track);
    if (has_track && !track.closed && static_cast<double>(st.start) > track.length)
        return CommandResult::fail("start " + std::to_string(st.start) + " m is past the track's end at " + std::to_string(track.length) + " m");
    if (!a.str("target").empty()) {
        const scene::LocalId target = scene::LocalId::parse(a.str("target"));
        if (d.find(target) == nullptr) return CommandResult::fail("no target entity " + a.str("target"));
        st.target.id = target.value;
    }
    if (!a.str("trigger").empty()) st.trigger = schema::intern(a.str("trigger"));
    const scene::LocalId parent = a.str("parent").empty() ? route : scene::LocalId::parse(a.str("parent"));
    if (d.find(parent) == nullptr) return CommandResult::fail("no parent " + a.str("parent"));
    const scene::LocalId id = a.str("id").empty() ? d.next_id() : scene::LocalId::parse(a.str("id"));
    if (!id.valid() || d.find(id) != nullptr) return CommandResult::fail("id: " + a.str("id") + " is not a free local id");
    const std::uint64_t stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
    scene::Command create = scene::cmd_create(a.str("name", "Station"), parent, 0xFFFFFFFFu, id);
    create.stable = stable;
    std::vector<scene::Command> batch{create, scene::cmd_set_component(id, "RouteStation", component_value("RouteStation", st))};
    CommandResult r = commit(s, id, std::move(batch), Object{{"route", Value(route.str())}, {"start", Value(static_cast<double>(st.start))}});
    if (!r.ok) return r;
    const Value at(s.select_created(id).str());
    r.value.set("id", at);
    // the log records the ids this run assigned so a replay reproduces the files
    Object o = a.params.as_object();
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "id" || kv.first == "stable"; }), o.end());
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("stable", Value(hex16(stable)));
    r.value.as_object().emplace_back("created", at);
    if (has_track) r.value.as_object().emplace_back("at", vec(track.point(static_cast<double>(st.start))));
    r.resolved = Value(std::move(o));
    return r;
}

// ---- ar.station.move ---------------------------------------------------------------------------------------------------------

CommandResult station_move(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_of(s, a, "id");
    const scene::Entity* e = d.find(id);
    ar::RouteStation st;
    if (e == nullptr || !read_component(*e, "RouteStation", st)) return CommandResult::fail("entity " + id.str() + " has no RouteStation");
    for (const char* k : {"start", "by", "length"})
        if (!finite_arg(a, k)) return CommandResult::fail(std::string(k) + " is a number of metres");
    if (a.get("start") == nullptr && a.get("by") == nullptr && a.get("length") == nullptr) return CommandResult::fail("pass start, by or length");
    double start = static_cast<double>(st.start);
    if (a.get("start") != nullptr) start = a.num("start");
    if (a.get("by") != nullptr) start += a.num("by");
    st.start = static_cast<float>(std::clamp(start, 0.0, static_cast<double>(kMaxStart)));
    if (a.get("length") != nullptr) st.length = static_cast<float>(std::clamp(a.num("length"), 0.0, static_cast<double>(kMaxStart)));
    std::string error;
    scene::LocalId route;
    ArTrackView track;
    const bool routed = route_of(s, a, "route", route, error);
    if (!routed && !a.str("route").empty()) return CommandResult::fail(error);
    const bool has_track = routed && track_of(s, d, route, track);
    if (has_track && !track.closed && static_cast<double>(st.start) > track.length)
        return CommandResult::fail("start " + std::to_string(st.start) + " m is past the track's end at " + std::to_string(track.length) + " m");
    Value next = component_value("RouteStation", st);
    // the references stay as the document has them
    if (const Value* old = component(*e, "RouteStation"))
        for (const char* k : {"target", "trigger"})
            if (const Value* v = old->find(k)) next.as_object().erase(std::remove_if(next.as_object().begin(), next.as_object().end(), [&](const auto& kv) { return kv.first == k; }), next.as_object().end()), next.as_object().emplace_back(k, *v);
    Object extra{{"start", Value(static_cast<double>(st.start))}, {"length", Value(static_cast<double>(st.length))}};
    if (has_track) extra.emplace_back("at", vec(track.point(static_cast<double>(st.start))));
    return commit(s, id, {scene::cmd_set_component(id, "RouteStation", std::move(next))}, std::move(extra));
}

// ---- ar.station.remove -------------------------------------------------------------------------------------------------------

CommandResult station_remove(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_of(s, a, "id");
    const scene::Entity* e = d.find(id);
    if (e == nullptr || component(*e, "RouteStation") == nullptr) return CommandResult::fail("entity " + id.str() + " has no RouteStation");
    return commit(s, id, {scene::cmd_destroy(id)}, Object{{"removed", Value(true)}});
}

// ---- ar.stations -------------------------------------------------------------------------------------------------------------

CommandResult stations(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    std::string error;
    scene::LocalId route;
    if (!route_of(s, a, "route", route, error)) return CommandResult::fail(error);
    ArTrackView track;
    const bool has_track = track_of(s, d, route, track);
    Array list;
    for (const scene::LocalId id : d.all())
        if (const scene::Entity* e = d.find(id); e != nullptr && component(*e, "RouteStation") != nullptr) list.push_back(station_value(d, id, has_track ? &track : nullptr));
    std::sort(list.begin(), list.end(), [](const Value& x, const Value& y) { return number(x.find("start"), 0) < number(y.find("start"), 0); });
    Object o{{"route", Value(route.str())}, {"stations", Value(std::move(list))}};
    if (has_track) o.emplace_back("track", Value(Object{{"length", Value(track.length)}, {"closed", Value(track.closed)}, {"points", whole(track.points.size())}}));
    ArMarkerView markers;
    const std::string map_error = ar_markers_view(s, d, route, markers);
    Array ml;
    for (const ArMarkerView::Marker& m : markers.markers) ml.push_back(Value(Object{{"id", whole(m.id)}, {"size", Value(m.size)}, {"at", vec(m.corners[4])}}));
    o.emplace_back("markers", Value(std::move(ml)));
    if (!map_error.empty()) o.emplace_back("map_error", Value(map_error));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kAdd[] = {{"start", "number", "metres along the route's track where the station fires", true},
                                 {"length", "number", "metres after start where it is left (default 0)", false},
                                 {"late_m", "number", "passed while hidden: fires on recovery within this many metres past start (default 5)", false},
                                 {"rearm_m", "number", "fires again only after the progress went this far back before start; 0 or less never (default 20)", false},
                                 {"target", "string", "an Animator entity whose trigger is set on entering", false},
                                 {"trigger", "string", "the animator parameter set to 1 on entering", false},
                                 {"route", "string", "the ArRoute entity (default: the scene's first)", false},
                                 {"parent", "string", "the new entity's parent (default: the route)", false},
                                 {"name", "string", "the new entity's name (default Station)", false},
                                 {"id", "string", "the local id to use (a replay passes the logged one)", false},
                                 {"stable", "string", "the stable id to use, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kMove[] = {{"id", "string", "the station entity (default: the primary)", false}, {"start", "number", "the new start in metres", false},
                                  {"by", "number", "metres to move the start by", false}, {"length", "number", "the new length in metres", false},
                                  {"route", "string", "the ArRoute entity whose track bounds the start (default: the scene's first)", false}};
constexpr CommandParam kRemove[] = {{"id", "string", "the station entity (default: the primary)", false}};
constexpr CommandParam kList[] = {{"route", "string", "the ArRoute entity (default: the scene's first)", false}};

}  // namespace

spline::Vec3d ArTrackView::point(double s) const {
    if (closed && length > 0) s -= std::floor(s / length) * length;
    return curve.evaluate(s).position;
}

bool ar_track_view(Session& s, const scene::Document& d, scene::LocalId route, scene::LocalId track, ArTrackView& out) {
    const scene::Entity* e = d.find(track);
    spline::Spline sp;
    if (e == nullptr || !read_component(*e, "Spline", sp) || sp.points.size() < 2) return false;
    // as the runtime places it: the route's world, then the track's own position and rotation in the route frame
    scene::Mat4 m = prefab_world_matrix(s, d, route);
    scene::Transform local;
    if (track != route && read_component(*e, "Transform", local)) m = m * scene::Mat4::trs(local.position, local.rotation, {1, 1, 1});
    out.points.clear();
    for (const spline::Vec3& p : sp.points) {
        const double x = static_cast<double>(p.x), y = static_cast<double>(p.y), z = static_cast<double>(p.z);
        auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * x + static_cast<double>(m.at(r, 1)) * y + static_cast<double>(m.at(r, 2)) * z + static_cast<double>(m.at(r, 3)); };
        out.points.push_back({row(0), row(1), row(2)});
    }
    out.curve = spline::Curve::build(out.points, sp.closed, static_cast<double>(sp.tension), std::max<std::uint32_t>(4, sp.samples_per_segment));
    out.closed = sp.closed;
    out.length = out.curve.empty() ? 0 : out.curve.length();
    return out.length > 0;
}

std::string ar_markers_view(Session& s, const scene::Document& d, scene::LocalId route, ArMarkerView& out) {
    out.markers.clear();
    const scene::Entity* e = d.find(route);
    const Value* c = e != nullptr ? component(*e, "ArRoute") : nullptr;
    const Value* path = c != nullptr ? c->find("map") : nullptr;
    if (path == nullptr || path->type() != Type::String || path->as_string().empty()) return "the route names no marker map";
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr) return "no project is open";
    std::string file, refusal;
    if (!root->inside(path->as_string(), file, refusal)) return "ArRoute.map: " + refusal;
    struct Cached {
        std::int64_t read_ns = 0;
        ar::MarkerMap map;
        std::string error;
    };
    static std::map<std::string, Cached> cache;
    Cached& k = cache[file];
    const std::int64_t now = platform::monotonic_ns();
    if (k.read_ns == 0 || now - k.read_ns > 1000000000) {
        k.read_ns = now, k.error.clear(), k.map = {};
        if (ar::read_marker_map(file, k.map, k.error) != ar::Status::Ok && k.error.empty()) k.error = "the marker map does not read";
    }
    if (!k.error.empty()) return file + ": " + k.error;
    const scene::Mat4 m = prefab_world_matrix(s, d, route);
    for (const ar::MapMarker& mk : k.map.markers) {
        ArMarkerView::Marker v;
        v.id = mk.id, v.size = static_cast<double>(mk.size);
        const scene::Mat4 place = m * scene::Mat4::trs(mk.pose.position, mk.pose.rotation, {1, 1, 1});
        const double h = v.size / 2, local[5][2] = {{-h, -h}, {h, -h}, {h, h}, {-h, h}, {0, 0}};
        for (int i = 0; i < 5; ++i) {
            auto row = [&](int r) { return static_cast<double>(place.at(r, 0)) * local[i][0] + static_cast<double>(place.at(r, 1)) * local[i][1] + static_cast<double>(place.at(r, 3)); };
            v.corners[i] = {row(0), row(1), row(2)};
        }
        out.markers.push_back(v);
    }
    return {};
}

void link_ar_editor_commands() noexcept { ar::link_ar_components(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("ar.station.add", "Add Route Station", "Entity", "", "adds a RouteStation at an arc length of the ArRoute's track, optionally setting an animator trigger on entering (manual 40)", kAdd, &station_add, true, true, true, None);
JAGE_EDITOR_COMMAND("ar.station.move", "Move Route Station", "Entity", "", "moves a station's start to a position or by a delta along the track, or changes its length", kMove, &station_move, true, true, true, None);
JAGE_EDITOR_COMMAND("ar.station.remove", "Remove Route Station", "Entity", "", "removes a station entity", kRemove, &station_remove, true, true, true, None);
JAGE_EDITOR_COMMAND("ar.stations", "Route Stations", "Entity", "", "the route's track, its stations with their places on the track and the marker map's markers: what the viewport's AR gizmos draw", kList, &stations, true, true, false, None);
