#include <algorithm>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/geo/geo.hpp"
#include "earth_place.hpp"

namespace jage::editor {
namespace {
namespace g = core::geo;
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value vec(const core::Vec3d& v) {
    Array a;
    a.emplace_back(v.x);
    a.emplace_back(v.y);
    a.emplace_back(v.z);
    return Value(std::move(a));
}
Value geodetic_json(const g::Geodetic& p) {
    Object o;
    o.emplace_back("lat", Value(p.lat));
    o.emplace_back("lon", Value(p.lon));
    o.emplace_back("height", Value(p.height));
    return Value(std::move(o));
}
bool latitude(const CommandArgs& a, std::string_view key, double& out, std::string& error) {
    if (a.get(key) == nullptr || !a.get(key)->is_number()) { error = std::string(key) + ": a latitude in degrees, -90 to 90"; return false; }
    out = a.num(key);
    if (out < -90 || out > 90) { error = std::string(key) + ": a latitude in degrees, -90 to 90"; return false; }
    return true;
}
bool number(const CommandArgs& a, std::string_view key, double& out, std::string& error, std::string_view what) {
    if (a.get(key) == nullptr || !a.get(key)->is_number()) { error = std::string(key) + ": " + std::string(what); return false; }
    out = a.num(key);
    return true;
}
bool refraction(const CommandArgs& a, double& k, std::string& error) {
    k = g::kStandardRefraction;
    if (a.get("k") != nullptr) k = a.num("k");
    else if (a.get("gradient") != nullptr) k = g::refraction_k(a.num("gradient"));
    if (!(k > 0)) { error = "k: an effective earth radius factor above 0 (4/3 standard radio atmosphere), or gradient in N-units per km"; return false; }
    return true;
}

CommandResult geo_convert(Session&, const CommandArgs& a) {
    std::string error;
    g::Geodetic p;
    core::Vec3d e;
    if (a.get("x") != nullptr || a.get("y") != nullptr || a.get("z") != nullptr) {
        if (!number(a, "x", e.x, error, "ECEF metres") || !number(a, "y", e.y, error, "ECEF metres") || !number(a, "z", e.z, error, "ECEF metres")) return CommandResult::fail(error);
        p = g::to_geodetic(e);
    } else {
        if (!latitude(a, "lat", p.lat, error) || !number(a, "lon", p.lon, error, "a longitude in degrees")) return CommandResult::fail(error);
        p.height = a.num("height", 0);
        e = g::to_ecef(p);
    }
    Object o;
    o.emplace_back("geodetic", geodetic_json(p));
    o.emplace_back("ecef", vec(e));
    const g::TileGrid grid;
    const g::TileKey k = g::tile_of(grid, p.lat, p.lon);
    Object tile;
    tile.emplace_back("row", Value(static_cast<std::int64_t>(k.row)));
    tile.emplace_back("col", Value(static_cast<std::int64_t>(k.col)));
    tile.emplace_back("rows", Value(static_cast<std::int64_t>(grid.rows)));
    o.emplace_back("tile", Value(std::move(tile)));
    Object radii;
    radii.emplace_back("meridional", Value(g::meridional_radius(p.lat)));
    radii.emplace_back("prime_vertical", Value(g::prime_vertical_radius(p.lat)));
    radii.emplace_back("gaussian", Value(g::gaussian_radius(p.lat)));
    o.emplace_back("radii", Value(std::move(radii)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult geo_inverse(Session&, const CommandArgs& a) {
    std::string error;
    double lat1 = 0, lon1 = 0, lat2 = 0, lon2 = 0;
    if (!latitude(a, "lat1", lat1, error) || !number(a, "lon1", lon1, error, "a longitude in degrees") || !latitude(a, "lat2", lat2, error) ||
        !number(a, "lon2", lon2, error, "a longitude in degrees"))
        return CommandResult::fail(error);
    const g::GeodesicInverse gi = g::geodesic_inverse(lat1, lon1, lat2, lon2);
    const g::RhumbInverse ri = g::rhumb_inverse(lat1, lon1, lat2, lon2);
    Object geod, rhumb, o;
    geod.emplace_back("distance", Value(gi.s12));
    geod.emplace_back("azimuth1", Value(gi.azi1));
    geod.emplace_back("azimuth2", Value(gi.azi2));
    geod.emplace_back("arc", Value(gi.a12));
    geod.emplace_back("reduced_length", Value(gi.m12));
    rhumb.emplace_back("distance", Value(ri.s12));
    rhumb.emplace_back("azimuth", Value(ri.azi12));
    o.emplace_back("geodesic", Value(std::move(geod)));
    o.emplace_back("rhumb", Value(std::move(rhumb)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult geo_direct(Session&, const CommandArgs& a) {
    std::string error;
    double lat = 0, lon = 0, azimuth = 0, distance = 0;
    if (!latitude(a, "lat", lat, error) || !number(a, "lon", lon, error, "a longitude in degrees") || !number(a, "azimuth", azimuth, error, "degrees clockwise from north") ||
        !number(a, "distance", distance, error, "metres"))
        return CommandResult::fail(error);
    Object o;
    if (a.flag("rhumb")) {
        const g::RhumbDirect r = g::rhumb_direct(lat, lon, azimuth, distance);
        o.emplace_back("lat", Value(r.lat2));
        o.emplace_back("lon", Value(r.lon2));
        o.emplace_back("reaches_pole", Value(r.reaches_pole));
    } else {
        const g::GeodesicDirect d = g::geodesic_direct(lat, lon, azimuth, distance);
        o.emplace_back("lat", Value(d.lat2));
        o.emplace_back("lon", Value(d.lon2));
        o.emplace_back("azimuth2", Value(d.azi2));
    }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult geo_horizon(Session&, const CommandArgs& a) {
    std::string error;
    double h = 0, k = 0;
    if (!number(a, "height", h, error, "observer or antenna height in metres") || !refraction(a, k, error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("k", Value(k));
    o.emplace_back("effective_radius", Value(g::effective_radius(g::mean_radius(), k)));
    o.emplace_back("horizon", Value(g::horizon_distance(h, k)));
    o.emplace_back("dip", Value(g::horizon_dip(h, k)));
    if (a.get("target_height") != nullptr) o.emplace_back("radar_horizon", Value(g::radar_horizon(h, a.num("target_height"), k)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult geo_los(Session&, const CommandArgs& a) {
    std::string error;
    g::Geodetic p1, p2;
    double k = 0;
    if (!latitude(a, "lat1", p1.lat, error) || !number(a, "lon1", p1.lon, error, "a longitude in degrees") || !latitude(a, "lat2", p2.lat, error) ||
        !number(a, "lon2", p2.lon, error, "a longitude in degrees") || !refraction(a, k, error))
        return CommandResult::fail(error);
    p1.height = a.num("h1", 0);
    p2.height = a.num("h2", 0);
    const g::LineOfSight l = g::line_of_sight(p1, p2, k);
    Object o;
    o.emplace_back("visible", Value(l.visible));
    o.emplace_back("distance", Value(l.distance));
    o.emplace_back("clearance", Value(l.clearance));
    o.emplace_back("horizon", Value(l.horizon));
    o.emplace_back("effective_radius", Value(l.radius));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult geo_tile(Session&, const CommandArgs& a) {
    std::string error;
    double lat = 0, lon = 0;
    if (!latitude(a, "lat", lat, error) || !number(a, "lon", lon, error, "a longitude in degrees")) return CommandResult::fail(error);
    g::TileGrid grid;
    if (a.get("rows") != nullptr) {
        const double rows = a.num("rows");
        if (rows < 1 || rows > 1073741824 || rows != static_cast<double>(static_cast<std::uint32_t>(rows))) return CommandResult::fail("rows: 1 to 2^30");
        grid.rows = static_cast<std::uint32_t>(rows);
    }
    const g::TileKey k = g::tile_of(grid, lat, lon);
    const g::TileBounds b = g::tile_bounds(grid, k);
    Object o, bounds;
    o.emplace_back("row", Value(static_cast<std::int64_t>(k.row)));
    o.emplace_back("col", Value(static_cast<std::int64_t>(k.col)));
    o.emplace_back("columns", Value(static_cast<std::int64_t>(g::tile_columns(grid, k.row))));
    bounds.emplace_back("lat0", Value(b.lat0));
    bounds.emplace_back("lat1", Value(b.lat1));
    bounds.emplace_back("lon0", Value(b.lon0));
    bounds.emplace_back("lon1", Value(b.lon1));
    o.emplace_back("bounds", Value(std::move(bounds)));
    o.emplace_back("centre", geodetic_json(g::tile_center(grid, k)));
    o.emplace_back("local", vec(g::to_local(g::tile_frame(grid, k), g::to_ecef({lat, lon, 0}))));
    return CommandResult::success(Value(std::move(o)));
}

// geo.place: the entity's WorldPosition from latitude, longitude, height and heading, as one undoable component.add
CommandResult geo_place(Session& s, const CommandArgs& a) {
    std::string error;
    g::Geodetic p;
    if (!latitude(a, "lat", p.lat, error) || !number(a, "lon", p.lon, error, "a longitude in degrees")) return CommandResult::fail(error);
    p.height = a.num("height", 0);
    const geo::WorldPosition wp = geo::from_geodetic(p, a.num("heading", 0));
    Object value;
    value.emplace_back("ecef", vec(wp.ecef));
    Array rot;
    rot.emplace_back(wp.rotation.x);
    rot.emplace_back(wp.rotation.y);
    rot.emplace_back(wp.rotation.z);
    rot.emplace_back(wp.rotation.w);
    value.emplace_back("rotation", Value(std::move(rot)));
    Object args;
    args.emplace_back("id", Value(a.str("id")));
    args.emplace_back("type", Value("WorldPosition"));
    args.emplace_back("value", Value(std::move(value)));
    CommandResult r = s.run("component.add", Value(std::move(args)));
    if (!r.ok) return r;
    Object o;
    o.emplace_back("geodetic", geodetic_json(p));
    o.emplace_back("ecef", vec(wp.ecef));
    return CommandResult::success(Value(std::move(o)));
}

Value origin_json(Session& s) {
    geo::FloatingOrigin& fo = *s.origin();
    const geo::WorldOrigin o = fo.state();
    Object out;
    out.emplace_back("space", Value(std::string(scene::world_space_name(o.space))));
    out.emplace_back("ecef", vec(o.ecef));
    if (o.space != scene::WorldSpace::Flat) out.emplace_back("geodetic", geodetic_json(g::to_geodetic(o.ecef)));
    out.emplace_back("focus", Value(static_cast<std::int64_t>(o.focus.id)));
    out.emplace_back("shift_distance", Value(o.shift_distance));
    out.emplace_back("shifts", Value(static_cast<std::int64_t>(o.shifts)));
    out.emplace_back("shifted_at", Value(static_cast<std::int64_t>(o.shifted_at)));
    out.emplace_back("requested", Value(o.requested));
    return Value(std::move(out));
}

// geo.origin: focus, shift_distance and a requested position apply at the next base step
CommandResult geo_origin(Session& s, const CommandArgs& a) {
    if (!s.playing()) return CommandResult::fail("not playing");
    if (s.origin() == nullptr) return CommandResult::fail("the play world has no floating origin: no entity has a WorldPosition or a WorldOrigin");
    std::string error;
    // checked first, then one edit of the WorldOrigin
    ecs::Entity focus = ecs::kNullEntity;
    const bool set_focus = a.get("focus") != nullptr;
    if (set_focus) {
        const std::string id = a.str("focus");
        if (!id.empty()) {
            focus = s.play_entity(scene::LocalId::parse(id));
            if (!focus.valid()) return CommandResult::fail("focus: no entity " + id + " in the play world");
        }
    }
    const bool set_distance = a.get("shift_distance") != nullptr;
    if (set_distance && !(a.num("shift_distance") >= 0)) return CommandResult::fail("shift_distance: metres, 0 or more");
    const bool set_xyz = a.get("x") != nullptr || a.get("y") != nullptr || a.get("z") != nullptr;
    const bool set_geod = a.get("lat") != nullptr || a.get("lon") != nullptr;
    if (set_xyz && set_geod) return CommandResult::fail("give either x, y, z or lat, lon");
    core::Vec3d req{};
    if (set_xyz) {
        if (!number(a, "x", req.x, error, "metres") || !number(a, "y", req.y, error, "metres") || !number(a, "z", req.z, error, "metres")) return CommandResult::fail(error);
    } else if (set_geod) {
        g::Geodetic p;
        if (!latitude(a, "lat", p.lat, error) || !number(a, "lon", p.lon, error, "a longitude in degrees")) return CommandResult::fail(error);
        p.height = a.num("height", 0);
        req = g::to_ecef(p);
    }
    const bool set_request = set_xyz || set_geod;
    if (set_focus || set_distance || set_request) s.edit_origin([&](geo::WorldOrigin& o) {
        if (set_focus) o.focus.id = focus.valid() ? focus.id() : 0;
        if (set_distance) o.shift_distance = a.num("shift_distance");
        if (set_request) { o.request = req; o.requested = true; }
    });
    s.touch("play");
    return CommandResult::success(origin_json(s));
}

constexpr CommandParam kConvert[] = {
    {"lat", "number", "latitude in degrees (with lon and height)", false}, {"lon", "number", "longitude in degrees", false},
    {"height", "number", "metres above the WGS84 ellipsoid (default 0)", false}, {"x", "number", "ECEF x in metres (with y and z: ECEF to geodetic)", false},
    {"y", "number", "ECEF y in metres", false}, {"z", "number", "ECEF z in metres", false}};
constexpr CommandParam kInverse[] = {{"lat1", "number", "latitude of point 1, degrees", true}, {"lon1", "number", "longitude of point 1, degrees", true},
                                     {"lat2", "number", "latitude of point 2, degrees", true}, {"lon2", "number", "longitude of point 2, degrees", true}};
constexpr CommandParam kDirect[] = {{"lat", "number", "start latitude, degrees", true}, {"lon", "number", "start longitude, degrees", true},
                                    {"azimuth", "number", "degrees clockwise from north", true}, {"distance", "number", "metres", true},
                                    {"rhumb", "bool", "follow the rhumb line (constant azimuth) instead of the geodesic", false}};
constexpr CommandParam kHorizon[] = {{"height", "number", "observer or antenna height in metres", true}, {"target_height", "number", "target height in metres: adds the radar horizon", false},
                                     {"k", "number", "effective earth radius factor (default 4/3, ITU-R P.834)", false},
                                     {"gradient", "number", "vertical refractivity gradient in N-units per km instead of k (standard -40)", false}};
constexpr CommandParam kLos[] = {{"lat1", "number", "latitude of point 1", true},  {"lon1", "number", "longitude of point 1", true}, {"h1", "number", "height of point 1 in metres", false},
                                 {"lat2", "number", "latitude of point 2", true},  {"lon2", "number", "longitude of point 2", true}, {"h2", "number", "height of point 2 in metres", false},
                                 {"k", "number", "effective earth radius factor (default 4/3)", false}, {"gradient", "number", "refractivity gradient in N-units per km instead of k", false}};
constexpr CommandParam kTile[] = {{"lat", "number", "latitude in degrees", true}, {"lon", "number", "longitude in degrees", true},
                                  {"rows", "number", "latitude bands of the grid (default 18000: 0.01 degree)", false}};
constexpr CommandParam kPlace[] = {{"id", "string", "the entity (default: the primary selection)", false}, {"lat", "number", "latitude in degrees", true},
                                   {"lon", "number", "longitude in degrees", true}, {"height", "number", "metres above the ellipsoid (default 0)", false},
                                   {"heading", "number", "degrees clockwise from north for the entity's forward axis -z (default 0)", false}};
constexpr CommandParam kOrigin[] = {{"focus", "string", "entity id the origin follows (\"\" for none)", false}, {"shift_distance", "number", "metres from the origin at which it moves onto the focus", false},
                                    {"lat", "number", "move the origin here at the next step (with lon and height)", false}, {"lon", "number", "longitude of the requested origin", false},
                                    {"height", "number", "height of the requested origin (default 0)", false},
                                    {"x", "number", "requested origin x in metres (with y and z, Flat or ECEF)", false}, {"y", "number", "requested origin y in metres", false},
                                    {"z", "number", "requested origin z in metres", false}};
// A root's Transform and WorldPosition as they expand.
struct EarthPlace {
    bool root = false, transform = false, on_earth = false;
    core::Vec3d position{}, ecef{};
    core::Quatd rotation{}, heading{};
};
bool read_numbers(const Value& component, std::string_view field, double* out, std::size_t n) {
    const Value* v = component.find(field);
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != n) return false;
    for (const Value& x : v->as_array()) if (!x.is_number()) return false;
    for (std::size_t i = 0; i < n; ++i) out[i] = v->as_array()[i].as_double();
    return true;
}
void read_place(const Value& component, std::string_view at, core::Vec3d& position, core::Quatd& rotation) {
    double p[3], q[4];
    if (read_numbers(component, at, p, 3)) position = {p[0], p[1], p[2]};
    if (read_numbers(component, "rotation", q, 4)) rotation = g::normalize(core::Quatd{q[0], q[1], q[2], q[3]});
}
EarthPlace place_of(streaming::PrefabSource& prefabs, const scene::Document& doc, scene::LocalId id) {
    EarthPlace out;
    const scene::Entity* e = doc.find(id);
    if (e == nullptr || e->parent.valid()) return out;
    out.root = true;
    Value v;
    out.on_earth = streaming::merged_component(prefabs, *e, "WorldPosition", v);
    if (!out.on_earth) return out;
    read_place(v, "ecef", out.ecef, out.heading);
    out.transform = streaming::merged_component(prefabs, *e, "Transform", v);
    if (out.transform) read_place(v, "position", out.position, out.rotation);
    return out;
}
bool same(const core::Vec3d& a, const core::Vec3d& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool same(const core::Quatd& a, const core::Quatd& b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; }

// The instances a command made.
void instances_of(const scene::Command& c, std::vector<scene::LocalId>& out) {
    for (const scene::Command& x : c.batch) instances_of(x, out);
    if (c.type == scene::CommandType::InstantiatePrefab) out.push_back(c.target);
}
struct PlaceEdits {
    std::vector<scene::LocalId> transforms, positions;
    bool roots = false;  // it can make a root: a creation, an instance, a reparent
};
void note(std::vector<scene::LocalId>& ids, scene::LocalId id) { if (std::ranges::find(ids, id) == ids.end()) ids.push_back(id); }
void place_edits(const scene::Command& c, PlaceEdits& out) {
    using T = scene::CommandType;
    for (const scene::Command& x : c.batch) place_edits(x, out);
    if (c.type == T::CreateEntity || c.type == T::InstantiatePrefab || c.type == T::Reparent) out.roots = true;
    if (c.type != T::SetComponent && c.type != T::RemoveComponent && c.type != T::SetProperty && c.type != T::SetOverride && c.type != T::ClearOverride) return;
    const auto edits = [&](std::string_view component, std::string_view at) {
        if (c.name == component) return true;
        const std::string field = std::string(component) + "/";
        const std::size_t i = c.name.find(field);
        if (i == std::string::npos || (i != 0 && c.name[i - 1] != '/')) return false;
        const std::string_view rest = std::string_view(c.name).substr(i + field.size());
        return rest.starts_with(at) || rest.starts_with("rotation");
    };
    if (edits("Transform", "position")) note(out.transforms, c.target);
    if (edits("WorldPosition", "ecef")) note(out.positions, c.target);
}

Value numbers(std::initializer_list<double> values) {
    Array a;
    for (const double v : values) a.emplace_back(v);
    return Value(std::move(a));
}
using Whole = std::function<bool(scene::LocalId, std::string_view)>;
void write_fields(const scene::Document& doc, scene::LocalId id, std::string_view component, std::initializer_list<std::pair<std::string_view, Value>> fields, const Whole& whole, std::vector<scene::Command>& out) {
    const scene::Entity& e = *doc.find(id);
    const auto own = e.components.find(std::string(component));
    if (own == e.components.end()) {
        for (const auto& [field, value] : fields) out.push_back(scene::cmd_set_override(id, std::string(component) + "/" + std::string(field), value));
        return;
    }
    if (!(whole && whole(id, component)) && std::ranges::all_of(fields, [&](const auto& f) { return own->second.find(f.first) != nullptr; })) {
        for (const auto& [field, value] : fields) out.push_back(scene::cmd_set_property(id, component, field, value));
        return;
    }
    Value all = own->second;
    for (const auto& [field, value] : fields) all.set(std::string(field), value);
    out.push_back(scene::cmd_set_component(id, component, std::move(all)));
}
void write_position(const scene::Document& doc, scene::LocalId id, const core::Vec3d& ecef, const core::Quatd& r, const Whole& whole, std::vector<scene::Command>& out) {
    write_fields(doc, id, "WorldPosition", {{"ecef", vec(ecef)}, {"rotation", numbers({r.x, r.y, r.z, r.w})}}, whole, out);
}
// The axes Transforms stand in: the level frame at an origin, in a Flat world its metres less the origin.
struct Axes {
    bool flat = false;
    g::LocalFrame at{};
    [[nodiscard]] core::Vec3d world(const core::Vec3d& p) const noexcept { return flat ? g::add(at.origin, p) : g::from_local(at, p); }
    [[nodiscard]] core::Vec3d local(const core::Vec3d& p) const noexcept { return flat ? g::sub(p, at.origin) : g::to_local(at, p); }
    // a rotation in these axes as a WorldPosition's at `place`, and back
    [[nodiscard]] core::Quatd heading(const core::Quatd& q, const core::Vec3d& place) const noexcept { return g::normalize(flat ? q : g::mul(g::transfer_rotation(at, g::enu_frame_at(place)), q)); }
    [[nodiscard]] core::Quatd turned(const EarthPlace& p) const noexcept { return flat ? p.heading : geo::local_rotation(at, geo::WorldPosition{p.ecef, p.heading}); }
};
void write_transform(const scene::Document& doc, scene::LocalId id, const EarthPlace& at, const Axes& axes, const Whole& whole, std::vector<scene::Command>& out) {
    const auto single = [](double v) {
        constexpr double most = static_cast<double>(std::numeric_limits<float>::max());
        return static_cast<double>(static_cast<float>(std::clamp(v, -most, most)));
    };
    const core::Vec3d p = axes.local(at.ecef);
    const core::Quatd q = axes.turned(at);
    write_fields(doc, id, "Transform", {{"position", numbers({single(p.x), single(p.y), single(p.z)})},
                                        {"rotation", numbers({single(q.x), single(q.y), single(q.z), single(q.w)})}}, whole, out);
}
}  // namespace

scene::Command with_earth_place(scene::Document& doc, streaming::PrefabSource& prefabs, const std::function<streaming::EarthFrame()>& frame, const scene::Command& command, std::span<const scene::LocalId> as_written,
                                const std::function<bool(scene::LocalId, std::string_view)>& whole) {
    PlaceEdits edits;
    place_edits(command, edits);
    if (doc.is_prefab() || (edits.transforms.empty() && edits.positions.empty() && !edits.roots)) return command;
    std::map<scene::LocalId, EarthPlace> before;
    for (const scene::LocalId id : edits.transforms) before.emplace(id, place_of(prefabs, doc, id));
    std::vector<scene::LocalId> added;
    for (const scene::LocalId id : edits.positions) if (!place_of(prefabs, doc, id).on_earth) added.push_back(id);
    if (edits.positions.empty() && !edits.roots && std::ranges::none_of(before, [](const auto& b) { return b.second.on_earth; })) return command;
    std::set<scene::LocalId> roots;
    if (edits.roots) for (const scene::LocalId id : doc.roots()) roots.insert(id);
    const scene::Result tried = scene::apply(doc, command);
    if (!tried.ok) return command;
    std::vector<scene::LocalId> ids = edits.transforms, made, instances;
    instances_of(tried.resolved, instances);
    for (const scene::LocalId id : edits.positions) note(ids, id);
    if (edits.roots) for (const scene::LocalId id : doc.roots()) if (!roots.contains(id)) { note(ids, id); made.push_back(id); }
    std::optional<streaming::EarthFrame> earth;
    Axes axes;
    std::vector<scene::Command> more;
    for (const scene::LocalId id : ids) {
        const EarthPlace now = place_of(prefabs, doc, id);
        if (!now.on_earth || !now.transform || std::ranges::find(as_written, id) != as_written.end()) continue;
        if (!earth) {
            earth = frame();
            axes = {earth->flat, earth->frame};
        }
        const auto was = before.find(id);
        const bool moved = was != before.end(), placed = std::ranges::find(edits.positions, id) != edits.positions.end();
        // a WorldPosition added at its default stands where the Transform is
        const bool unset = std::ranges::find(added, id) != added.end() && same(now.ecef, geo::WorldPosition{}.ecef);
        const bool fresh = unset || std::ranges::find(made, id) != made.end() || (moved && !(was->second.on_earth && was->second.transform));
        if (unset && !earth->set) continue;
        // an instance stands where its prefab's place on the Earth is, unless the command itself puts its Transform somewhere
        const bool asset = !moved && std::ranges::find(instances, id) != instances.end();
        if (fresh ? !unset && (asset || (same(now.position, core::Vec3d{}) && same(now.rotation, core::Quatd{}))) : placed && !moved) {
            if (earth->set) write_transform(doc, id, now, axes, whole, more);
            continue;
        }
        if (placed && !fresh) continue;  // the edit names both
        const EarthPlace& old = fresh ? now : was->second;
        if (earth->set && fresh) {
            const core::Vec3d ecef = axes.world(now.position);
            write_position(doc, id, ecef, axes.heading(now.rotation, ecef), whole, more);
        } else if (earth->set) {
            // the edit's own move and turn go onto the place: a pair that stood apart stays apart by as much
            const core::Vec3d ecef = same(now.position, old.position) ? old.ecef : axes.world(g::add(axes.local(old.ecef), g::sub(now.position, old.position)));
            const bool kept = same(ecef, old.ecef) && same(now.rotation, old.rotation);
            const core::Quatd stood = axes.turned(old);
            const core::Quatd turn = g::mul(now.rotation, core::Quatd{-old.rotation.x, -old.rotation.y, -old.rotation.z, old.rotation.w});
            const core::Quatd level = same(now.rotation, old.rotation) ? stood : g::normalize(g::mul(turn, stood));
            write_position(doc, id, ecef, kept ? old.heading : axes.heading(level, ecef), whole, more);
        } else if (!fresh && !same(old.ecef, core::Vec3d{})) {
            const Axes there{false, g::enu_frame_at(old.ecef)};
            const core::Vec3d ecef = same(now.position, old.position) ? old.ecef : there.world(g::sub(now.position, old.position));
            const core::Quatd turn = g::mul(now.rotation, core::Quatd{-old.rotation.x, -old.rotation.y, -old.rotation.z, old.rotation.w});
            const bool kept = same(ecef, old.ecef) && same(now.rotation, old.rotation);
            write_position(doc, id, ecef, kept ? old.heading : there.heading(g::mul(turn, old.heading), ecef), whole, more);
        }
    }
    (void)scene::apply(doc, tried.inverse);
    if (more.empty()) return command;
    scene::Command out = tried.resolved;  // the ids the try assigned
    if (out.type != scene::CommandType::Batch) out = scene::cmd_batch({std::move(out)});
    out.batch.insert(out.batch.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
    return out;
}

void link_geo_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("geo.convert", "Convert Coordinates", "Geo", "", "geodetic (lat, lon, height) to ECEF or ECEF (x, y, z) to geodetic on WGS84, with the tile and the radii of curvature (jage geo convert)", kConvert, &geo_convert, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.inverse", "Distance and Bearing", "Geo", "", "geodesic distance and azimuths (Karney) and the rhumb line between two points (jage geo inverse)", kInverse, &geo_inverse, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.direct", "Destination Point", "Geo", "", "the point at a distance along a geodesic or a rhumb line from a start and azimuth (jage geo direct)", kDirect, &geo_direct, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.horizon", "Horizon and Radar Horizon", "Geo", "", "horizon distance, dip and radar horizon with refraction as an effective earth radius factor (jage geo horizon)", kHorizon, &geo_horizon, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.los", "Line of Sight", "Geo", "", "line of sight between two points over the curved earth with refraction (jage geo los)", kLos, &geo_los, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.tile", "Tile of a Point", "Geo", "", "the streaming tile of a point, its bounds, centre and the point in the tile's frame (jage geo tile)", kTile, &geo_tile, false, false, false, None);
JAGE_EDITOR_COMMAND("geo.place", "Place on the Earth", "Geo", "", "sets an entity's WorldPosition from latitude, longitude, height and heading: one undoable component.add, which the command log records", kPlace, &geo_place, true, true, false, None);
JAGE_EDITOR_COMMAND("geo.origin", "Floating Origin", "Play", "", "the play-mode floating origin: position, focus, shift distance and shifts; sets the focus, the shift distance or requests a move at the next step", kOrigin, &geo_origin, true, false, true, None);
