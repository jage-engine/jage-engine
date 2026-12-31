// tool.paint and paint.*: trees, bushes, undergrowth and rocks painted by command (manual 14, "Paint Objects").
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"

#include "object_brush.hpp"
#include "object_brush_set.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value number(float v) {
    double d = static_cast<double>(v);
    (void)core::json::read_number(core::json::shortest_number(v), d);
    return Value(d);
}
bool within(const CommandArgs& a, std::string_view key, double low, double high, float& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr || v->is_null()) return true;
    const double d = v->is_number() ? v->as_double() : std::nan("");
    if (!(d >= low && d <= high)) { error = std::string(key) + ": " + core::json::shortest_number(static_cast<float>(low)) + " to " + core::json::shortest_number(static_cast<float>(high)); return false; }
    out = static_cast<float>(d);
    return true;
}
bool numbers(const Value& v, std::size_t least, std::size_t most, std::vector<double>& out) {
    out.clear();
    if (v.type() != Type::Array || v.as_array().size() < least || v.as_array().size() > most) return false;
    for (const Value& n : v.as_array()) {
        if (!n.is_number() || !std::isfinite(n.as_double()) || std::fabs(n.as_double()) > 1e7) return false;
        out.push_back(n.as_double());
    }
    return true;
}
bool parse_mode(std::string_view text, brush::Mode& out) {
    for (const brush::Mode m : {brush::Mode::Paint, brush::Mode::Erase, brush::Mode::Thin, brush::Mode::Replace}) if (brush::mode_name(m) == text) { out = m; return true; }
    return false;
}

// What a stroke paints with and on: the arguments over the brush's own.
bool read_brush(Session& s, const CommandArgs& a, ObjectBrushSettings& b, std::string& error) {
    b.set = a.str("set", b.set);
    if (a.get("only") != nullptr) b.only = a.str("only");
    if (a.get("mode") != nullptr && !parse_mode(a.str("mode"), b.mode)) { error = "mode: paint, erase, thin or replace"; return false; }
    if (!within(a, "radius", 0.1, 200, b.radius, error) || !within(a, "soft", 0, 1, b.soft, error)) return false;
    if (!within(a, "density", 0, 1, b.density, error) || !within(a, "keep", 0, 1, b.keep, error)) return false;
    std::uint64_t seed = b.seed;
    if (!a.whole("seed", b.seed, 0, 0xFFFFFFFFull, seed, error)) return false;
    b.seed = static_cast<std::uint32_t>(seed);
    b.terrain = a.flag("terrain", b.terrain);
    b.objects = a.flag("objects", b.objects);
    b.loose = a.flag("loose", b.loose);
    if (const Value* v = a.get("layers"); v != nullptr && !v->is_null()) {
        if (v->is_number()) {
            std::uint64_t mask = 0;
            if (!a.whole("layers", 0, 0, 0xFFFFFFFFull, mask, error)) return false;
            b.layers = static_cast<std::uint32_t>(mask);
        } else if (v->type() == Type::Array) {
            const std::array<std::string, 32> names = render_layer_names(s);
            b.layers = 0;
            for (const Value& n : v->as_array()) {
                const auto it = n.type() == Type::String && !n.as_string().empty() ? std::find(names.begin(), names.end(), n.as_string()) : names.end();
                if (it == names.end()) { error = "layers: the project has no render layer " + (n.type() == Type::String ? n.as_string() : std::string("of that kind")); return false; }
                b.layers |= 1u << static_cast<unsigned>(it - names.begin());
            }
        } else { error = "layers: a list of render layer names, or their mask"; return false; }
    }
    if (!b.terrain && !b.objects) { error = "terrain and objects are both off: nothing is left to paint on"; return false; }
    return true;
}

Value state_of(Session& s) {
    ObjectBrush& brush = object_brush(s);
    const ObjectBrushSettings& b = brush.settings;
    Array sets, layers;
    for (const std::string& name : brush.sets()) sets.emplace_back(name);
    const std::shared_ptr<const brush::PaintSet> now = brush.set();
    const std::array<std::string, 32> names = render_layer_names(s);
    if (b.layers != ~0u) for (std::size_t i = 0; i < names.size(); ++i) if ((b.layers >> i & 1) != 0 && !names[i].empty()) layers.emplace_back(names[i]);
    const ObjectBrush::Count count = brush.count(b.set);
    Object o{{"active", Value(brush.active())}, {"set", Value(b.set)}, {"sets", Value(std::move(sets))}, {"only", Value(b.only)}, {"mode", Value(brush::mode_name(b.mode))}, {"radius", number(b.radius)},
             {"density", number(b.density)}, {"keep", number(b.keep)}, {"soft", number(b.soft)}, {"seed", whole(b.seed)}, {"terrain", Value(b.terrain)}, {"objects", Value(b.objects)}, {"loose", Value(b.loose)}};
    if (b.layers != ~0u) o.emplace_back("layers", Value(std::move(layers)));
    if (now != nullptr) o.emplace_back("entries", Value([&] { Array list; for (const brush::Entry& e : now->entries) list.push_back(brush::entry_json(e)); return list; }()));
    o.emplace_back("painted", Value(Object{{"objects", whole(count.objects)}, {"changed", whole(count.changed)}, {"groups", whole(count.groups)}, {"moved", whole(count.moved)}}));
    o.emplace_back("status", Value(brush.status()));
    return Value(std::move(o));
}

bool known_set(ObjectBrush& brush, const ObjectBrushSettings& b, std::string& error) {
    if (b.set.empty()) { error = "the project has no paint set: paint.palette with new makes one"; return false; }
    const std::shared_ptr<const brush::PaintSet> set = brush.set(b.set, error);
    if (set == nullptr) return false;
    if (!b.only.empty() && set->find(b.only) < 0) { error = "the paint set " + b.set + " has no " + b.only; return false; }
    return true;
}

CommandResult tool_paint(Session& s, const CommandArgs& a) {
    ObjectBrush& brush = object_brush(s);
    (void)brush.set();  // takes the first one while none is in use
    if (a.flag("list")) return CommandResult::success(state_of(s));
    ObjectBrushSettings next = brush.settings;
    std::string error;
    if (!read_brush(s, a, next, error)) return CommandResult::fail(error);
    if (next.set != brush.settings.set && a.get("only") == nullptr) next.only.clear();
    if ((a.get("set") != nullptr || a.get("only") != nullptr) && !known_set(brush, next, error)) return CommandResult::fail(error);
    brush.settings = next;
    s.tool = std::string(kPaintTool);
    s.touch("tool");
    return CommandResult::success(state_of(s));
}

constexpr std::string_view kForm = "points: [[x, z] or [x, y, z], ...] in metres of the world, or {at, normal, radius, joined} each";
bool read_points(const Value& list, float radius, std::vector<ObjectBrush::Point>& out, std::string& error) {
    error = std::string(kForm);
    if (list.type() != Type::Array) return false;
    std::vector<double> at;
    for (const Value& v : list.as_array()) {
        ObjectBrush::Point p;
        p.radius = radius;
        const bool full = v.type() == Type::Object;
        const Value* place = full ? v.find("at") : &v;
        if (place == nullptr || !numbers(*place, 2, 3, at)) return false;
        p.x = at.front();
        p.z = at.back();
        if (at.size() == 3) p.y = at[1];
        if (full) {
            CommandArgs of;
            of.params = v;
            if (const Value* n = of.get("normal"); n != nullptr && !n->is_null()) {
                if (!numbers(*n, 3, 3, at) || std::hypot(at[0], at[1], at[2]) < 1e-3) return false;
                const double l = std::hypot(at[0], at[1], at[2]);
                p.normal = schema::Vec3{static_cast<float>(at[0] / l), static_cast<float>(at[1] / l), static_cast<float>(at[2] / l)};
            }
            if (!within(of, "radius", 0.1, 200, p.radius, error)) return false;
            p.joined = of.flag("joined", true);
        }
        out.push_back(p);
    }
    error.clear();
    return true;
}
// The brush in rows over a rectangle, so close that its hard part takes every corner and the edge between two rows.
bool cover_area(const std::vector<double>& r, bool own_radius, ObjectBrushSettings& b, std::vector<ObjectBrush::Point>& out, std::string& error) {
    const double x0 = std::min(r[0], r[2]), x1 = std::max(r[0], r[2]), z0 = std::min(r[1], r[3]), z1 = std::max(r[1], r[3]);
    for (;;) {
        out.clear();
        const double radius = static_cast<double>(b.radius), hard = radius * std::max(0.25, 1 - static_cast<double>(b.soft));
        const double in_x = std::min(hard * 0.75, (x1 - x0) / 2), in_z = std::min(hard * 0.6, (z1 - z0) / 2);
        const double rows = std::max(1.0, std::ceil((z1 - z0 - 2 * in_z) / (hard * 1.2)) + 1), steps = std::max(1.0, std::ceil((x1 - x0 - 2 * in_x) / radius) + 1);
        if (rows * steps > 4000) {
            if (!own_radius && b.radius < 64) { b.radius = std::min(64.0f, b.radius * 1.5f); continue; }
            error = "area: too large for a brush of " + core::json::shortest_number(b.radius) + " m, take a larger radius or several areas";
            return false;
        }
        const auto between = [](double from, double to, double i, double n) { return n > 1 ? from + (to - from) * i / (n - 1) : (from + to) / 2; };
        for (double i = 0; i < rows; ++i)
            for (double k = 0; k < steps; ++k) {
                ObjectBrush::Point p;
                p.x = between(x0 + in_x, x1 - in_x, std::fmod(i, 2) < 1 ? k : steps - 1 - k, steps);
                p.z = between(z0 + in_z, z1 - in_z, i, rows);
                p.radius = b.radius;
                p.joined = k > 0;
                out.push_back(p);
            }
        return true;
    }
}

CommandResult stroke_with(Session& s, const CommandArgs& a, std::optional<brush::Mode> mode, const char* command) {
    if (s.playing()) return CommandResult::fail("Play runs: a stroke is an edit of the scene, stop it first");
    if (s.active() == nullptr) return CommandResult::fail("no open scene in edit mode");
    ObjectBrush& brush = object_brush(s);
    brush.sets_changed();
    (void)brush.set();
    ObjectBrushSettings with = brush.settings;
    std::string error;
    with.mode = mode.value_or(brush::Mode::Paint);
    if (a.get("only") == nullptr) with.only.clear();
    if (!read_brush(s, a, with, error) || !known_set(brush, with, error)) return CommandResult::fail(error);
    if (with.mode == brush::Mode::Thin) { with.density = with.keep; if (!within(a, "density", 0, 1, with.density, error)) return CommandResult::fail(error); }
    ObjectBrush::Request q;
    const Value *points = a.get("points"), *area = a.get("area");
    if ((points == nullptr) == (area == nullptr)) return CommandResult::fail("points or area: where the stroke goes");
    std::vector<double> box;
    if (points != nullptr ? !read_points(*points, with.radius, q.points, error) : !numbers(*area, 4, 4, box)) return CommandResult::fail(points != nullptr ? error : "area: [x0, z0, x1, z1] in metres of the world");
    if (points == nullptr && !cover_area(box, a.get("radius") != nullptr, with, q.points, error)) return CommandResult::fail(error);
    if (!a.str("stable").empty() && !scene::parse_stable_ref(a.str("stable"), q.stable)) return CommandResult::fail("stable: 16 hex digits");
    q.limit_seconds = a.num("timeout", q.limit_seconds);
    if (!(q.limit_seconds >= 1 && q.limit_seconds <= 86400)) return CommandResult::fail("timeout: 1 to 86400 seconds");
    q.set = with.set;
    q.only = with.only;
    q.mode = with.mode;
    q.density = with.density;
    q.soft = with.soft;
    q.seed = with.seed;
    q.terrain = with.terrain;
    q.objects = with.objects;
    q.layers = with.layers;
    q.loose = with.loose;
    q.command = command;
    return brush.stroke(q);
}
CommandResult paint_stroke(Session& s, const CommandArgs& a) { return stroke_with(s, a, std::nullopt, "paint.stroke"); }
CommandResult paint_erase(Session& s, const CommandArgs& a) { return stroke_with(s, a, brush::Mode::Erase, "paint.erase"); }
CommandResult paint_thin(Session& s, const CommandArgs& a) { return stroke_with(s, a, brush::Mode::Thin, "paint.thin"); }
CommandResult paint_replace(Session& s, const CommandArgs& a) { return stroke_with(s, a, brush::Mode::Replace, "paint.replace"); }

CommandResult paint_again(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("Play runs: painting again is an edit of the scene, stop it first");
    if (s.active() == nullptr) return CommandResult::fail("no open scene in edit mode");
    ObjectBrush& brush = object_brush(s);
    brush.sets_changed();
    ObjectBrush::Again q;
    std::string error;
    q.set = a.str("set");
    if (const Value* ids = a.get("ids"); ids != nullptr && !ids->is_null()) {
        if (ids->type() != Type::Array) return CommandResult::fail("ids: a list of ids");
        for (const Value& id : ids->as_array()) q.ids.push_back(id.type() == Type::String ? scene::LocalId::parse(id.as_string()) : scene::LocalId{});
    }
    if (const Value* area = a.get("area"); area != nullptr && !area->is_null()) {
        std::vector<double> box;
        if (!numbers(*area, 4, 4, box)) return CommandResult::fail("area: [x0, z0, x1, z1] in metres of the world");
        q.area = brush::Box{std::min(box[0], box[2]), std::min(box[1], box[3]), std::max(box[0], box[2]), std::max(box[1], box[3])};
    }
    if (a.get("seed") != nullptr) {
        std::uint64_t seed = 0;
        if (!a.whole("seed", 0, 0, 0xFFFFFFFFull, seed, error)) return CommandResult::fail(error);
        q.seed = static_cast<std::uint32_t>(seed);
    }
    if (a.get("density") != nullptr) {
        float density = 1;
        if (!within(a, "density", 0.01, 100, density, error)) return CommandResult::fail(error);
        q.density = density;
    }
    if (!a.str("stable").empty() && !scene::parse_stable_ref(a.str("stable"), q.stable)) return CommandResult::fail("stable: 16 hex digits");
    q.limit_seconds = a.num("timeout", q.limit_seconds);
    if (!(q.limit_seconds >= 1 && q.limit_seconds <= 86400)) return CommandResult::fail("timeout: 1 to 86400 seconds");
    return brush.again(q);
}

Value palette_value(ObjectBrush& brush, const std::string& of) {
    Array sets, entries;
    std::string unread;
    for (const std::string& n : brush.sets()) sets.emplace_back(n);
    if (const std::shared_ptr<const brush::PaintSet> set = of.empty() ? nullptr : brush.set(of, unread)) for (const brush::Entry& e : set->entries) entries.push_back(brush::entry_json(e));
    return Value(Object{{"set", Value(of)}, {"file", Value(of.empty() ? std::string() : brush::set_path(of))}, {"sets", Value(std::move(sets))}, {"entries", Value(std::move(entries))}});
}

CommandResult paint_palette(Session& s, const CommandArgs& a) {
    if (s.project() == nullptr) return CommandResult::fail("no project is open");
    ObjectBrush& brush = object_brush(s);
    brush.sets_changed();
    (void)brush.set();
    std::string error;
    const std::string name = a.str("set", brush.settings.set), copy = a.str("save_as"), entry = a.str("entry");
    const bool fresh = a.flag("new"), removes = a.flag("remove"), takes_out = a.flag("take_out");
    const Value *prefabs = a.get("prefabs"), *fields = a.get("fields");
    const bool changes = fresh || removes || takes_out || !copy.empty() || prefabs != nullptr || fields != nullptr;
    if (!changes) {
        if (a.get("set") != nullptr && brush.set(name, error) == nullptr) return CommandResult::fail(error);
        return CommandResult::success(palette_value(brush, name));
    }
    if (s.playing()) return CommandResult::fail("Play runs: stop it first, a paint set is a file of the project");
    if (name.empty()) return CommandResult::fail("set: how the paint set is called");
    if (removes && (fresh || takes_out || !copy.empty() || prefabs != nullptr || fields != nullptr)) return CommandResult::fail("remove goes with nothing but set");
    brush::PaintSet set;
    set.name = name;
    if (fresh) { if (!brush::good_set_name(name, error)) return CommandResult::fail(error); }
    else if (!brush::load_set(s, name, set, error)) return CommandResult::fail(error);
    if (prefabs != nullptr) {
        if (prefabs->type() != Type::Array) return CommandResult::fail("prefabs: a list of prefabs/<name>");
        brush::Kind kind = brush::Kind::Tree;
        const std::string said = a.str("kind");
        if (!said.empty() && !brush::parse_kind(said, kind)) return CommandResult::fail("kind: tree, rock, bush or undergrowth");
        for (const Value& v : prefabs->as_array()) {
            const std::string path = v.type() == Type::String ? v.as_string() : std::string();
            const auto& known = s.project()->documents();
            const auto it = std::find_if(known.begin(), known.end(), [&](const scene::DocumentEntry& d) { return d.kind == "prefab" && (d.path == path || d.name == path); });
            if (it == known.end()) return CommandResult::fail("the project has no prefab " + path);
            brush::Entry e = said.empty() ? brush::entry_of(it->path) : brush::entry_of(it->path, kind);
            const std::string base = e.name;
            for (int n = 2; set.find(e.name) >= 0; ++n) e.name = base + " " + std::to_string(n);
            set.entries.push_back(std::move(e));
        }
    }
    if (takes_out || fields != nullptr) {
        const int at = set.find(entry);
        if (at < 0) return CommandResult::fail(entry.empty() ? "entry: which of the set's" : "the paint set " + name + " has no " + entry);
        if (takes_out) set.entries.erase(set.entries.begin() + at);
        else {
            brush::Entry& e = set.entries[static_cast<std::size_t>(at)];
            const std::string was = e.name;
            if (!brush::change_entry(*fields, e, error)) return CommandResult::fail(error);
            if (e.name != was && std::count_if(set.entries.begin(), set.entries.end(), [&](const brush::Entry& o) { return o.name == e.name; }) > 1) return CommandResult::fail("the paint set has a " + e.name + " already");
            if (brush.settings.set == name && brush.settings.only == was) brush.settings.only = e.name;
        }
    }
    if (!copy.empty()) set.name = copy;
    FilePlan plan(removes ? "Remove Paint Set " + name : fresh ? "New Paint Set " + name : !copy.empty() ? "Save Paint Set " + copy : "Change Paint Set " + name);
    if (!(removes ? brush::plan_set_removal(s, name, plan, error) : brush::plan_set(s, set, fresh || !copy.empty(), plan, error))) return CommandResult::fail(error);
    return files_first(s, "paint.palette", a, std::move(plan), [name, made = set.name, removes, uses = fresh || !copy.empty()](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        ObjectBrush& now = object_brush(to);
        now.sets_changed();
        if (removes) { if (now.settings.set == name) { now.settings.set.clear(); now.settings.only.clear(); } }
        else if (uses) { now.settings.set = made; now.settings.only.clear(); }
        to.touch("tool");
        (void)now.set();
        return CommandResult::success(palette_value(now, removes ? now.settings.set : made));
    });
}

constexpr CommandParam kTool[] = {
    {"set", "string", "the paint set (default: the one in use)", false},
    {"only", "string", "one entry of the set, painted alone; empty for all", false},
    {"mode", "string", "paint, erase, thin or replace", false},
    {"radius", "number", "the brush's radius in metres, 0.1 to 200", false},
    {"density", "number", "how many of the places are taken, 0 to 1", false},
    {"keep", "number", "the density Thin Out leaves, 0 to 1", false},
    {"soft", "number", "how much of the brush thins out towards its edge, 0 to 1", false},
    {"seed", "number", "of the objects made for a set in a chunk, 0 to 4294967295: another one, other places", false},
    {"terrain", "bool", "paints on terrain", false},
    {"objects", "bool", "paints on meshes: rocks, bridges, roads", false},
    {"layers", "array", "the render layers of the meshes it paints on, by name (all)", false},
    {"loose", "bool", "Erase also takes objects of the set's prefabs that were placed by hand (off)", false},
    {"list", "bool", "answers the sets, the brush and what is painted and changes nothing", false},
};
constexpr CommandParam kStroke[] = {
    {"points", "array", "[[x, z] or [x, y, z], ...] in metres of the world, or {at, normal, radius, joined}; without y the ground there gives it", false},
    {"area", "array", "[x0, z0, x1, z1] instead of points: the brush goes over the rectangle in rows", false},
    {"set", "string", "the paint set (default: the one in use)", false},
    {"only", "string", "one entry of the set, painted alone; empty for all", false},
    {"mode", "string", "paint (default), erase, thin or replace", false},
    {"radius", "number", "the brush's radius in metres, 0.1 to 200", false},
    {"density", "number", "how many of the places are taken, 0 to 1", false},
    {"keep", "number", "the density thin leaves, 0 to 1", false},
    {"soft", "number", "how much of the brush thins out towards its edge, 0 to 1", false},
    {"seed", "number", "of the objects made for a set in a chunk, 0 to 4294967295: another one, other places", false},
    {"terrain", "bool", "paints on terrain", false},
    {"objects", "bool", "paints on meshes: rocks, bridges, roads", false},
    {"layers", "array", "the render layers of the meshes it paints on, by name (all)", false},
    {"loose", "bool", "Erase also takes objects of the set's prefabs that were placed by hand (off)", false},
    {"stable", "string", "where the new objects' stable ids begin, 16 hex digits (random)", false},
    {"timeout", "number", "seconds to wait at most, 1 to 86400 (600); past it nothing is changed, unless it is going into the scenes already: then it ends whole", false},
};
constexpr CommandParam kErase[] = {
    {"points", "array", "[[x, z] or [x, y, z], ...] in metres of the world, or {at, normal, radius, joined}; without y the ground there gives it", false},
    {"area", "array", "[x0, z0, x1, z1] instead of points: the brush goes over the rectangle in rows", false},
    {"set", "string", "the paint set (default: the one in use)", false},
    {"only", "string", "one entry of the set, painted alone; empty for all", false},
    {"radius", "number", "the brush's radius in metres, 0.1 to 200", false},
    {"soft", "number", "how much of the brush thins out towards its edge, 0 to 1", false},
    {"loose", "bool", "Erase also takes objects of the set's prefabs that were placed by hand (off)", false},
    {"timeout", "number", "seconds to wait at most, 1 to 86400 (600); past it nothing is changed, unless it is going into the scenes already: then it ends whole", false},
};
constexpr CommandParam kThin[] = {
    {"points", "array", "[[x, z] or [x, y, z], ...] in metres of the world, or {at, normal, radius, joined}; without y the ground there gives it", false},
    {"area", "array", "[x0, z0, x1, z1] instead of points: the brush goes over the rectangle in rows", false},
    {"set", "string", "the paint set (default: the one in use)", false},
    {"only", "string", "one entry of the set, painted alone; empty for all", false},
    {"radius", "number", "the brush's radius in metres, 0.1 to 200", false},
    {"density", "number", "the density that stays, 0 to 1", false},
    {"soft", "number", "how much of the brush thins out towards its edge, 0 to 1", false},
    {"timeout", "number", "seconds to wait at most, 1 to 86400 (600); past it nothing is changed, unless it is going into the scenes already: then it ends whole", false},
};
constexpr CommandParam kReplace[] = {
    {"points", "array", "[[x, z] or [x, y, z], ...] in metres of the world, or {at, normal, radius, joined}; without y the ground there gives it", false},
    {"area", "array", "[x0, z0, x1, z1] instead of points: the brush goes over the rectangle in rows", false},
    {"set", "string", "the paint set (default: the one in use)", false},
    {"only", "string", "one entry of the set, painted alone; empty for all", false},
    {"radius", "number", "the brush's radius in metres, 0.1 to 200", false},
    {"soft", "number", "how much of the brush thins out towards its edge, 0 to 1", false},
    {"stable", "string", "where the new objects' stable ids begin, 16 hex digits (random)", false},
    {"timeout", "number", "seconds to wait at most, 1 to 86400 (600); past it nothing is changed, unless it is going into the scenes already: then it ends whole", false},
};
constexpr CommandParam kAgain[] = {
    {"set", "string", "the paint set (default: every one that painted here)", false},
    {"ids", "array", "the objects a set's objects lie in; one stands for all the set has in its scene (default: every one in the scene or the world)", false, true},
    {"area", "array", "[x0, z0, x1, z1]: only the chunks it meets", false},
    {"seed", "number", "another one gives other places; without it they stay", false},
    {"density", "number", "times the density it was painted with, 0.01 to 100", false},
    {"stable", "string", "where the new objects' stable ids begin, 16 hex digits (random)", false},
    {"timeout", "number", "seconds to wait at most, 1 to 86400 (3600); past it nothing is changed, unless it is going into the scenes already: then it ends whole", false},
};
constexpr CommandParam kPalette[] = {
    {"set", "string", "the paint set (default: the one in use); alone the answer lists its entries", false},
    {"new", "bool", "makes the set", false},
    {"save_as", "string", "writes the set under another name and uses that one", false},
    {"remove", "bool", "removes the set's file", false},
    {"prefabs", "array", "prefabs/<name> each: adds them with the rules of their kind", false},
    {"kind", "string", "of the added ones: tree, rock, bush or undergrowth (default: what the name says)", false},
    {"entry", "string", "the entry to change or take out", false},
    {"fields", "object", "its rules: name, prefab, kind, share, spacing, room, scale, turn, tilt, sink, follow, slope, height, layers, water, in_water", false},
    {"take_out", "bool", "takes the entry out of the set", false},
};
}  // namespace

void link_object_brush_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("tool.paint", "Paint Objects", "View", "", "the brush for trees, bushes, undergrowth and rocks: a left drag in the Scene view paints with a paint set (manual 14)", kTool, &tool_paint, true, false, false, None);
JAGE_EDITOR_COMMAND("paint.stroke", "Paint Objects Stroke", "Entity", "", "a stroke of the object brush from points or over an area: the set's objects by their rules, each in its chunk; one undo step", kStroke, &paint_stroke, true, true, true, None);
JAGE_EDITOR_COMMAND("paint.erase", "Erase Painted Objects", "Entity", "", "takes painted objects away along points or in an area; one undo step", kErase, &paint_erase, true, true, true, None);
JAGE_EDITOR_COMMAND("paint.thin", "Thin Out Painted Objects", "Entity", "", "leaves fewer painted objects, as evenly spread, along points or in an area; one undo step", kThin, &paint_thin, true, true, true, None);
JAGE_EDITOR_COMMAND("paint.replace", "Replace Painted Objects", "Entity", "", "puts others of the set's prefabs, or the one of `only`, in the places of painted objects; one undo step", kReplace, &paint_replace, true, true, true, None);
JAGE_EDITOR_COMMAND("paint.again", "Paint Again", "Entity", "", "paints the strokes of a set again with its rules as they are now, another seed or density; what was changed by hand stays; one undo step", kAgain, &paint_again, true, true, true, None);
JAGE_EDITOR_COMMAND("paint.palette", "Paint Set", "View", "", "lists, makes, copies and changes paint sets, one file each below assets/paint/", kPalette, &paint_palette, true, false, true, None);
