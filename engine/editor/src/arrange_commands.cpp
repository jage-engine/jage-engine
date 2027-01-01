// Align, distribute, align-to-view and view-to-selection document commands (manual 14, "Align and distribute").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/transform.hpp"
#include "calm_numbers.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

struct V3d {
    double x = 0, y = 0, z = 0;
};
struct Q4d {
    double x = 0, y = 0, z = 0, w = 1;
};
struct AffD {
    double m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
};

Q4d q_mul(Q4d a, Q4d b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Q4d q_conj(Q4d q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
Q4d q_unit(Q4d q) noexcept {
    const double l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return l > 1e-12 ? Q4d{q.x / l, q.y / l, q.z / l, q.w / l} : Q4d{};
}
V3d v_norm(V3d v) noexcept {
    const double l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return l > 1e-12 ? V3d{v.x / l, v.y / l, v.z / l} : V3d{};
}

AffD aff_mul(const AffD& a, const AffD& b) noexcept {
    AffD r;
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row) {
            r.m[col * 3 + row] = a.m[0 * 3 + row] * b.m[col * 3 + 0] +
                                 a.m[1 * 3 + row] * b.m[col * 3 + 1] +
                                 a.m[2 * 3 + row] * b.m[col * 3 + 2];
        }
    }
    for (int row = 0; row < 3; ++row) {
        r.m[9 + row] = a.m[0 * 3 + row] * b.m[9] + a.m[1 * 3 + row] * b.m[10] +
                       a.m[2 * 3 + row] * b.m[11] + a.m[9 + row];
    }
    return r;
}

AffD aff_inverse(const AffD& a) noexcept {
    const double c00 = a.m[4] * a.m[8] - a.m[5] * a.m[7];
    const double c01 = a.m[5] * a.m[6] - a.m[3] * a.m[8];
    const double c02 = a.m[3] * a.m[7] - a.m[4] * a.m[6];
    const double det = a.m[0] * c00 + a.m[1] * c01 + a.m[2] * c02;
    if (std::fabs(det) <= 1e-18) return AffD{};
    const double inv = 1.0 / det;
    AffD r;
    r.m[0] = c00 * inv;
    r.m[1] = (a.m[2] * a.m[7] - a.m[1] * a.m[8]) * inv;
    r.m[2] = (a.m[1] * a.m[5] - a.m[2] * a.m[4]) * inv;
    r.m[3] = c01 * inv;
    r.m[4] = (a.m[0] * a.m[8] - a.m[2] * a.m[6]) * inv;
    r.m[5] = (a.m[2] * a.m[3] - a.m[0] * a.m[5]) * inv;
    r.m[6] = c02 * inv;
    r.m[7] = (a.m[1] * a.m[6] - a.m[0] * a.m[7]) * inv;
    r.m[8] = (a.m[0] * a.m[4] - a.m[1] * a.m[3]) * inv;
    for (int row = 0; row < 3; ++row) {
        r.m[9 + row] = -(r.m[0 * 3 + row] * a.m[9] + r.m[1 * 3 + row] * a.m[10] + r.m[2 * 3 + row] * a.m[11]);
    }
    return r;
}

AffD aff_translation(double x, double y, double z) noexcept {
    AffD r;
    r.m[9] = x;
    r.m[10] = y;
    r.m[11] = z;
    return r;
}

AffD aff_from_trs_json(const Value& v) {
    double pos[3] = {0, 0, 0}, rot[4] = {0, 0, 0, 1}, scl[3] = {1, 1, 1};
    const auto read_d = [](const Value* arr, int n, double* out) {
        if (arr == nullptr || arr->type() != core::json::Type::Array || arr->as_array().size() < static_cast<std::size_t>(n)) return;
        for (int i = 0; i < n; ++i) {
            if (arr->as_array()[static_cast<std::size_t>(i)].is_number()) out[i] = arr->as_array()[static_cast<std::size_t>(i)].as_double();
        }
    };
    read_d(v.find("position"), 3, pos);
    read_d(v.find("rotation"), 4, rot);
    read_d(v.find("scale"), 3, scl);
    const double x = rot[0], y = rot[1], z = rot[2], w = rot[3];
    AffD r;
    r.m[0] = (1.0 - 2.0 * (y * y + z * z)) * scl[0];
    r.m[1] = (2.0 * (x * y + z * w)) * scl[0];
    r.m[2] = (2.0 * (x * z - y * w)) * scl[0];
    r.m[3] = (2.0 * (x * y - z * w)) * scl[1];
    r.m[4] = (1.0 - 2.0 * (x * x + z * z)) * scl[1];
    r.m[5] = (2.0 * (y * z + x * w)) * scl[1];
    r.m[6] = (2.0 * (x * z + y * w)) * scl[2];
    r.m[7] = (2.0 * (y * z - x * w)) * scl[2];
    r.m[8] = (1.0 - 2.0 * (x * x + y * y)) * scl[2];
    r.m[9] = pos[0];
    r.m[10] = pos[1];
    r.m[11] = pos[2];
    return r;
}

AffD world_affine_of(const scene::Document& doc, scene::LocalId id) {
    std::vector<const scene::Entity*> chain;
    for (const scene::Entity* e = doc.find(id); e != nullptr && chain.size() < 256;
         e = e->parent.valid() ? doc.find(e->parent) : nullptr) {
        chain.push_back(e);
    }
    AffD r;
    for (std::size_t i = chain.size(); i-- > 0;) {
        if (const auto af = chain[i]->components.find("AffineTransform"); af != chain[i]->components.end()) {
            AffD a;
            if (scene::read_affine_json(af->second, a.m)) {
                r = aff_mul(r, a);
                continue;
            }
        }
        if (const auto tr = chain[i]->components.find("Transform"); tr != chain[i]->components.end()) {
            r = aff_mul(r, aff_from_trs_json(tr->second));
        }
    }
    return r;
}

Q4d quat_of_columns(V3d c0, V3d c1, V3d c2) noexcept {
    c0 = v_norm(c0);
    c1 = v_norm(c1);
    c2 = v_norm(c2);
    const double trace = c0.x + c1.y + c2.z;
    Q4d q;
    if (trace > 0.0) {
        const double s = std::sqrt(trace + 1.0) * 2.0;
        q = {(c1.z - c2.y) / s, (c2.x - c0.z) / s, (c0.y - c1.x) / s, s * 0.25};
    } else if (c0.x > c1.y && c0.x > c2.z) {
        const double s = std::sqrt(1.0 + c0.x - c1.y - c2.z) * 2.0;
        q = {s * 0.25, (c1.x + c0.y) / s, (c2.x + c0.z) / s, (c1.z - c2.y) / s};
    } else if (c1.y > c2.z) {
        const double s = std::sqrt(1.0 + c1.y - c0.x - c2.z) * 2.0;
        q = {(c1.x + c0.y) / s, s * 0.25, (c2.y + c1.z) / s, (c2.x - c0.z) / s};
    } else {
        const double s = std::sqrt(1.0 + c2.z - c0.x - c1.y) * 2.0;
        q = {(c2.x + c0.z) / s, (c2.y + c1.z) / s, s * 0.25, (c0.y - c1.x) / s};
    }
    return q_unit(q);
}

Q4d quat_of_aff(const AffD& a) noexcept {
    return quat_of_columns({a.m[0], a.m[1], a.m[2]}, {a.m[3], a.m[4], a.m[5]}, {a.m[6], a.m[7], a.m[8]});
}

AffD aff_from_camera(const Camera& c) noexcept {
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    AffD a;
    a.m[0] = static_cast<double>(rt[0]);  a.m[1] = static_cast<double>(rt[1]);  a.m[2] = static_cast<double>(rt[2]);
    a.m[3] = static_cast<double>(up[0]);  a.m[4] = static_cast<double>(up[1]);  a.m[5] = static_cast<double>(up[2]);
    a.m[6] = -static_cast<double>(fw[0]); a.m[7] = -static_cast<double>(fw[1]); a.m[8] = -static_cast<double>(fw[2]);
    a.m[9] = static_cast<double>(c.x);    a.m[10] = static_cast<double>(c.y);   a.m[11] = static_cast<double>(c.z);
    return a;
}

Value json_vec3(double x, double y, double z) {
    Array a;
    a.emplace_back(x);
    a.emplace_back(y);
    a.emplace_back(z);
    return Value(std::move(a));
}

Value json_vec4(double x, double y, double z, double w) {
    Array a;
    a.emplace_back(x);
    a.emplace_back(y);
    a.emplace_back(z);
    a.emplace_back(w);
    return Value(std::move(a));
}

Value json_d12(const double m[12]) {
    Array a;
    a.reserve(12);
    for (int i = 0; i < 12; ++i) a.emplace_back(m[i]);
    return Value(std::move(a));
}

const scene::Document* edited_doc(Session& s) noexcept {
    if (s.playing()) return s.play_document();
    const OpenDocument* d = s.active();
    return d != nullptr ? d->doc.get() : nullptr;
}

bool parse_axis(std::string_view text, int& axis, std::string& canonical) {
    if (text == "x" || text == "X") { axis = 0; canonical = "x"; return true; }
    if (text == "y" || text == "Y") { axis = 1; canonical = "y"; return true; }
    if (text == "z" || text == "Z") { axis = 2; canonical = "z"; return true; }
    return false;
}

// Selected or requested entities with a Transform/AffineTransform, excluding descendants of another entry.
bool resolve_roots(Session& s, const CommandArgs& a, const scene::Document& doc, std::vector<scene::LocalId>& out, std::string& error) {
    std::vector<scene::LocalId> raw;
    if (const Value* ids = a.get("ids"); ids != nullptr) {
        if (ids->type() != core::json::Type::Array) { error = "ids must be an array of entity ids"; return false; }
        for (const Value& v : ids->as_array()) {
            if (v.type() != core::json::Type::String) { error = "each entry of ids is an entity id string"; return false; }
            const scene::LocalId id = v.as_string() == "primary" ? s.primary() : scene::LocalId::parse(v.as_string());
            if (!id.valid() || doc.find(id) == nullptr) { error = "no such entity " + v.as_string(); return false; }
            raw.push_back(id);
        }
    } else if (const Value* one = a.get("id"); one != nullptr) {
        if (one->type() != core::json::Type::String) { error = "id must be an entity id string"; return false; }
        const scene::LocalId id = one->as_string() == "primary" ? s.primary() : scene::LocalId::parse(one->as_string());
        if (!id.valid() || doc.find(id) == nullptr) { error = "no such entity " + one->as_string(); return false; }
        raw.push_back(id);
    } else {
        raw = s.selection();
    }
    out.clear();
    for (const scene::LocalId id : raw) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr || (!e->components.contains("Transform") && !e->components.contains("AffineTransform"))) continue;
        bool carried = false;
        for (const scene::Entity* p = e->parent.valid() ? doc.find(e->parent) : nullptr; p != nullptr && !carried;
             p = p->parent.valid() ? doc.find(p->parent) : nullptr) {
            carried = std::find(raw.begin(), raw.end(), p->id) != raw.end();
        }
        if (!carried && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    return true;
}

struct Item {
    scene::LocalId id;
    std::string name;
    bool affine = false;
    bool locked = false;
    AffD world;
    AffD parent_inv;
    double at[3] = {0, 0, 0};  // the local position as the document writes it
    double lo[3] = {0, 0, 0};
    double hi[3] = {0, 0, 0};
};

double item_center(const Item& it, int axis) noexcept { return 0.5 * (it.lo[axis] + it.hi[axis]); }
double item_size(const Item& it, int axis) noexcept { return it.hi[axis] - it.lo[axis]; }

// Collects world transforms, lock status and (when requested) drawn bounds in one renderer pass.
std::vector<Item> collect_items(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& ids, bool use_bounds) {
    SceneView& view = scene_view(s);
    EntityDrawnMap drawn_map;
    if (use_bounds) {
        if (view.available()) {
            std::string rerr;
            if (!view.render_now(rerr)) s.log(core::Severity::Warning, "viewport", rerr);
        }
        build_drawn_map(s, drawn_map);
    }
    std::vector<Item> items;
    items.reserve(ids.size());
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        Item it;
        it.id = id;
        it.name = e->name;
        it.affine = e->components.contains("AffineTransform");
        it.locked = mark_of(s.edit_marks.locked, doc, id) != Mark::None;
        it.world = world_affine_of(doc, id);
        it.parent_inv = e->parent.valid() ? aff_inverse(world_affine_of(doc, e->parent)) : AffD{};
        if (const auto tr = e->components.find("Transform"); tr != e->components.end())
            if (const Value* at = tr->second.find("position"); at != nullptr && at->type() == core::json::Type::Array && at->as_array().size() == 3)
                for (std::size_t c = 0; c < 3; ++c) it.at[c] = at->as_array()[c].as_double();
        float lo[3], hi[3];
        const scene::LocalId one[1] = {id};
        if (use_bounds && lookup_drawn_bounds(s, doc, drawn_map, one, lo, hi)) {
            for (int c = 0; c < 3; ++c) {
                // the picture's bounds stand on the 32 bit position; the rest is what it lost of the document's
                const double at = it.world.m[9 + c], rest = at - static_cast<double>(static_cast<float>(at));
                it.lo[c] = static_cast<double>(lo[c]) + rest; it.hi[c] = static_cast<double>(hi[c]) + rest;
            }
        } else {
            for (int c = 0; c < 3; ++c) { it.lo[c] = it.hi[c] = it.world.m[9 + c]; }
        }
        items.push_back(std::move(it));
    }
    return items;
}

std::string locked_summary(const std::vector<Item>& items, Array& out) {
    std::string names;
    for (const Item& it : items) {
        if (!it.locked) continue;
        if (!names.empty()) names += ", ";
        names += it.name;
        Object entry;
        entry.emplace_back("id", Value(it.id.str()));
        entry.emplace_back("name", Value(it.name));
        out.emplace_back(Value(std::move(entry)));
    }
    return names;
}

void push_world_translation(const Item& it, double dx, double dy, double dz, std::vector<scene::Command>& batch, Array& moved) {
    const AffD next_world = aff_mul(aff_translation(dx, dy, dz), it.world);
    const AffD next_local = aff_mul(it.parent_inv, next_world);
    if (it.affine) {
        batch.push_back(scene::cmd_set_property(it.id, "AffineTransform", "matrix", json_d12(next_local.m)));
    } else {
        double step[3];
        for (int i = 0; i < 3; ++i) step[i] = it.parent_inv.m[i] * dx + it.parent_inv.m[3 + i] * dy + it.parent_inv.m[6 + i] * dz;
        drop_noise(step);
        for (int i = 0; i < 3; ++i) step[i] = step[i] == 0 ? it.at[i] : tidy(it.at[i] + step[i]);
        batch.push_back(scene::cmd_set_property(it.id, "Transform", "position", json_vec3(step[0], step[1], step[2])));
    }
    Object entry;
    entry.emplace_back("id", Value(it.id.str()));
    entry.emplace_back("name", Value(it.name));
    entry.emplace_back("position", json_vec3(next_world.m[9], next_world.m[10], next_world.m[11]));
    moved.emplace_back(Value(std::move(entry)));
}

CommandResult apply_arrange_batch(Session& s, std::vector<scene::Command> batch) {
    if (batch.empty()) return CommandResult::success(Value(Object{}));
    const scene::Result r = batch.size() == 1 ? s.apply(batch[0]) : s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{}));
}

CommandResult transform_align(Session& s, const CommandArgs& a) {
    const scene::Document* doc = edited_doc(s);
    if (doc == nullptr) return CommandResult::fail("no scene open");
    int axis = 0;
    std::string axis_name;
    if (!parse_axis(a.str("axis", "x"), axis, axis_name)) return CommandResult::fail("axis must be x, y or z");
    const std::string to_raw = a.str("to", "center");
    std::string to;
    if (to_raw == "min" || to_raw == "max" || to_raw == "primary") to = to_raw;
    else if (to_raw == "center" || to_raw == "centre") to = "center";
    else return CommandResult::fail("to must be min, center, max or primary");
    const std::string by_raw = a.str("by", "bounds");
    std::string by;
    if (by_raw == "bounds") by = "bounds";
    else if (by_raw == "position" || by_raw == "positions" || by_raw == "pivot" || by_raw == "pivots") by = "position";
    else return CommandResult::fail("by must be bounds or position");

    std::vector<scene::LocalId> ids;
    std::string error;
    if (!resolve_roots(s, a, *doc, ids, error)) return CommandResult::fail(error);
    if (ids.size() < 2) return CommandResult::fail("select at least two entities to align");

    const std::vector<Item> items = collect_items(s, *doc, ids, by == "bounds");
    Array locked_json;
    const std::string locked_names = locked_summary(items, locked_json);
    const std::size_t locked_count = locked_json.size();
    if (locked_count == items.size()) return CommandResult::fail("all selected entities are locked: " + locked_names);

    double sel_lo = items[0].lo[axis], sel_hi = items[0].hi[axis];
    for (const Item& it : items) {
        sel_lo = std::min(sel_lo, it.lo[axis]);
        sel_hi = std::max(sel_hi, it.hi[axis]);
    }
    double target = 0.0;
    if (to == "min") {
        target = sel_lo;
    } else if (to == "max") {
        target = sel_hi;
    } else if (to == "center") {
        target = 0.5 * (sel_lo + sel_hi);
    } else {
        const auto pit = std::find_if(items.begin(), items.end(), [&](const Item& it) { return it.id == s.primary(); });
        const Item& anchor = pit != items.end() ? *pit : items.front();
        target = item_center(anchor, axis);
    }

    std::vector<scene::Command> batch;
    Array moved;
    for (const Item& it : items) {
        if (it.locked) continue;
        const double current = to == "min" ? it.lo[axis] : to == "max" ? it.hi[axis] : item_center(it, axis);
        const double delta = target - current;
        if (std::fabs(delta) <= 1e-9) continue;
        double d[3] = {0, 0, 0};
        d[axis] = delta;
        push_world_translation(it, d[0], d[1], d[2], batch, moved);
    }
    if (!locked_names.empty()) s.log(core::Severity::Warning, "editor", "transform.align: skipped locked entities: " + locked_names);
    const CommandResult applied = apply_arrange_batch(s, std::move(batch));
    if (!applied.ok) return applied;
    Object o;
    o.emplace_back("axis", Value(axis_name));
    o.emplace_back("to", Value(to));
    o.emplace_back("by", Value(by));
    o.emplace_back("target", Value(target));
    o.emplace_back("moved", Value(std::move(moved)));
    o.emplace_back("locked", Value(std::move(locked_json)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult transform_distribute(Session& s, const CommandArgs& a) {
    const scene::Document* doc = edited_doc(s);
    if (doc == nullptr) return CommandResult::fail("no scene open");
    int axis = 0;
    std::string axis_name;
    if (!parse_axis(a.str("axis", "x"), axis, axis_name)) return CommandResult::fail("axis must be x, y or z");
    const std::string mode_raw = a.str("mode", "positions");
    std::string mode;
    if (mode_raw == "positions" || mode_raw == "position" || mode_raw == "pivots" || mode_raw == "pivot" || mode_raw == "centers" || mode_raw == "centres") mode = "positions";
    else if (mode_raw == "gaps" || mode_raw == "bounds") mode = "gaps";
    else return CommandResult::fail("mode must be positions or gaps");

    std::vector<scene::LocalId> ids;
    std::string error;
    if (!resolve_roots(s, a, *doc, ids, error)) return CommandResult::fail(error);
    if (ids.size() < 3) return CommandResult::fail("select at least three entities to distribute");

    const std::vector<Item> items = collect_items(s, *doc, ids, mode == "gaps");
    Array locked_json;
    const std::string locked_names = locked_summary(items, locked_json);
    if (locked_json.size() == items.size()) return CommandResult::fail("all selected entities are locked: " + locked_names);

    std::vector<std::size_t> order(items.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t i, std::size_t j) {
        return item_center(items[i], axis) < item_center(items[j], axis);
    });

    std::vector<scene::Command> batch;
    Array moved;
    double spacing = 0.0;
    const std::size_t n = order.size();
    if (mode == "positions") {
        const double first = items[order.front()].world.m[9 + axis];
        const double last = items[order.back()].world.m[9 + axis];
        spacing = (last - first) / static_cast<double>(n - 1);
        for (std::size_t k = 1; k + 1 < n; ++k) {
            const Item& it = items[order[k]];
            if (it.locked) continue;
            const double goal = first + spacing * static_cast<double>(k);
            const double delta = goal - it.world.m[9 + axis];
            if (std::fabs(delta) <= 1e-9) continue;
            double d[3] = {0, 0, 0};
            d[axis] = delta;
            push_world_translation(it, d[0], d[1], d[2], batch, moved);
        }
    } else {
        const double span = items[order.back()].hi[axis] - items[order.front()].lo[axis];
        double total_size = 0.0;
        for (const std::size_t idx : order) total_size += item_size(items[idx], axis);
        spacing = (span - total_size) / static_cast<double>(n - 1);
        double cursor = items[order.front()].hi[axis] + spacing;
        for (std::size_t k = 1; k + 1 < n; ++k) {
            const Item& it = items[order[k]];
            const double size = item_size(it, axis);
            if (!it.locked) {
                const double delta = cursor - it.lo[axis];
                if (std::fabs(delta) > 1e-9) {
                    double d[3] = {0, 0, 0};
                    d[axis] = delta;
                    push_world_translation(it, d[0], d[1], d[2], batch, moved);
                }
            }
            cursor += size + spacing;
        }
    }
    if (!locked_names.empty()) s.log(core::Severity::Warning, "editor", "transform.distribute: skipped locked entities: " + locked_names);
    const CommandResult applied = apply_arrange_batch(s, std::move(batch));
    if (!applied.ok) return applied;
    Object o;
    o.emplace_back("axis", Value(axis_name));
    o.emplace_back("mode", Value(mode));
    o.emplace_back(mode == "gaps" ? "gap" : "step", Value(spacing));
    o.emplace_back("moved", Value(std::move(moved)));
    o.emplace_back("locked", Value(std::move(locked_json)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult transform_align_to_view(Session& s, const CommandArgs& a) {
    const scene::Document* doc = edited_doc(s);
    if (doc == nullptr) return CommandResult::fail("no scene open");
    std::vector<scene::LocalId> ids;
    std::string error;
    if (!resolve_roots(s, a, *doc, ids, error)) return CommandResult::fail(error);
    if (ids.empty()) return CommandResult::fail("nothing selected");

    const std::vector<Item> items = collect_items(s, *doc, ids, false);
    Array locked_json;
    const std::string locked_names = locked_summary(items, locked_json);
    if (locked_json.size() == items.size()) return CommandResult::fail("all selected entities are locked: " + locked_names);

    const bool match_fov = a.flag("fov", true);
    const AffD cam_aff = aff_from_camera(s.camera);
    const Q4d cam_rot = quat_of_aff(cam_aff);

    std::vector<scene::Command> batch;
    Array moved;
    for (const Item& it : items) {
        if (it.locked) continue;
        const scene::Entity* e = doc->find(it.id);
        if (e == nullptr) continue;
        const AffD parent_world = e->parent.valid() ? world_affine_of(*doc, e->parent) : AffD{};
        const Q4d parent_rot = e->parent.valid() ? quat_of_aff(parent_world) : Q4d{};
        const AffD local_pos_aff = aff_mul(it.parent_inv, cam_aff);
        if (it.affine) {
            double scl[3] = {1.0, 1.0, 1.0};
            for (int c = 0; c < 3; ++c) {
                scl[c] = std::sqrt(it.world.m[c * 3 + 0] * it.world.m[c * 3 + 0] +
                                   it.world.m[c * 3 + 1] * it.world.m[c * 3 + 1] +
                                   it.world.m[c * 3 + 2] * it.world.m[c * 3 + 2]);
            }
            AffD target_world = cam_aff;
            for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) target_world.m[c * 3 + r] *= scl[c];
            const AffD next_local = aff_mul(it.parent_inv, target_world);
            batch.push_back(scene::cmd_set_property(it.id, "AffineTransform", "matrix", json_d12(next_local.m)));
        } else {
            const Q4d local_rot = q_unit(q_mul(q_conj(parent_rot), cam_rot));
            batch.push_back(scene::cmd_set_property(it.id, "Transform", "position", json_vec3(local_pos_aff.m[9], local_pos_aff.m[10], local_pos_aff.m[11])));
            batch.push_back(scene::cmd_set_property(it.id, "Transform", "rotation", json_vec4(local_rot.x, local_rot.y, local_rot.z, local_rot.w)));
        }
        if (match_fov && e->components.contains("Camera")) {
            batch.push_back(scene::cmd_set_property(it.id, "Camera", "fov", Value(static_cast<double>(s.camera.fov))));
        }
        Object entry;
        entry.emplace_back("id", Value(it.id.str()));
        entry.emplace_back("name", Value(it.name));
        entry.emplace_back("position", json_vec3(cam_aff.m[9], cam_aff.m[10], cam_aff.m[11]));
        entry.emplace_back("rotation", json_vec4(cam_rot.x, cam_rot.y, cam_rot.z, cam_rot.w));
        moved.emplace_back(Value(std::move(entry)));
    }
    if (!locked_names.empty()) s.log(core::Severity::Warning, "editor", "transform.align_to_view: skipped locked entities: " + locked_names);
    const CommandResult applied = apply_arrange_batch(s, std::move(batch));
    if (!applied.ok) return applied;
    Object o;
    o.emplace_back("moved", Value(std::move(moved)));
    o.emplace_back("locked", Value(std::move(locked_json)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult view_to_selection(Session& s, const CommandArgs& a) {
    const scene::Document* doc = edited_doc(s);
    if (doc == nullptr) return CommandResult::fail("no scene open");
    scene::LocalId id;
    if (const Value* one = a.get("id"); one != nullptr) {
        if (one->type() != core::json::Type::String) return CommandResult::fail("id must be an entity id string");
        id = one->as_string() == "primary" ? s.primary() : scene::LocalId::parse(one->as_string());
    } else if (s.primary().valid()) {
        id = s.primary();
    } else if (!s.selection().empty()) {
        id = s.selection().front();
    }
    const scene::Entity* e = id.valid() ? doc->find(id) : nullptr;
    if (e == nullptr) return CommandResult::fail("nothing selected");
    if (!e->components.contains("Transform") && !e->components.contains("AffineTransform")) {
        return CommandResult::fail("entity " + e->name + " has no Transform");
    }
    const AffD w = world_affine_of(*doc, id);
    const V3d rt = v_norm({w.m[0], w.m[1], w.m[2]});
    const V3d fw = v_norm({-w.m[6], -w.m[7], -w.m[8]});
    const double pitch = std::clamp(std::asin(std::clamp(fw.y, -1.0, 1.0)), -1.55, 1.55);
    const double horiz = std::hypot(fw.x, fw.z);
    const double yaw = horiz > 1e-6 ? std::atan2(fw.x, -fw.z) : std::atan2(rt.z, rt.x);

    if (s.camera.mode_2d && (std::fabs(yaw) > 1e-4 || std::fabs(pitch) > 1e-4)) set_camera_2d(s, false);
    Camera& c = s.camera;
    c.x = static_cast<float>(w.m[9]);
    c.y = static_cast<float>(w.m[10]);
    c.z = static_cast<float>(w.m[11]);
    c.yaw = s.camera.mode_2d ? 0.0f : static_cast<float>(yaw);
    c.pitch = s.camera.mode_2d ? 0.0f : static_cast<float>(pitch);

    bool matched_camera = false;
    if (a.flag("fov", true)) {
        if (const auto cit = e->components.find("Camera"); cit != e->components.end()) {
            if (const Value* fv = cit->second.find("fov"); fv != nullptr && fv->is_number() && std::isfinite(fv->as_double())) {
                c.fov = std::clamp(static_cast<float>(fv->as_double()), 5.0f, 150.0f);
                matched_camera = true;
            }
        }
    }
    s.camera_moved();
    Object o;
    o.emplace_back("entity", Value(id.str()));
    o.emplace_back("name", Value(e->name));
    o.emplace_back("matched_camera", Value(matched_camera));
    o.emplace_back("x", Value(static_cast<double>(c.x)));
    o.emplace_back("y", Value(static_cast<double>(c.y)));
    o.emplace_back("z", Value(static_cast<double>(c.z)));
    o.emplace_back("yaw", Value(static_cast<double>(c.yaw)));
    o.emplace_back("pitch", Value(static_cast<double>(c.pitch)));
    o.emplace_back("fov", Value(static_cast<double>(c.fov)));
    o.emplace_back("focus", Value(static_cast<double>(c.focus)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kAlign[] = {
    {"axis", "string", "world axis to align on: x, y or z (default x)", false},
    {"to", "string", "reference edge or point: min, center, max or primary (default center)", false},
    {"by", "string", "bounds (drawn bounds, falling back to position) or position (default bounds)", false},
    {"ids", "array", "entities to align (default: the selection; a selected parent carries its children)", false},
};
constexpr CommandParam kDistribute[] = {
    {"axis", "string", "world axis to distribute along: x, y or z (default x)", false},
    {"mode", "string", "positions (even spacing between pivots) or gaps (even gaps between drawn bounds; default positions)", false},
    {"ids", "array", "entities to distribute (default: the selection; a selected parent carries its children)", false},
};
constexpr CommandParam kAlignToView[] = {
    {"id", "string", "entity to move and turn to the scene view (default: the selection)", false},
    {"ids", "array", "entities to move and turn to the scene view (default: the selection)", false},
    {"fov", "bool", "copy the scene view's vertical fov into a Camera component (default true)", false},
};
constexpr CommandParam kViewToSelection[] = {
    {"id", "string", "entity to move the scene view to (default: the primary selected entity)", false},
    {"fov", "bool", "copy a Camera component's vertical fov into the scene view (default true)", false},
};
}  // namespace

core::json::Value scene_view_transform(const Camera& camera) {
    const auto pose = aff_from_camera(camera);
    const auto rotation = quat_of_aff(pose);
    return Object{{"position", json_vec3(pose.m[9], pose.m[10], pose.m[11])},
                  {"rotation", json_vec4(rotation.x, rotation.y, rotation.z, rotation.w)}, {"fov", camera.fov}};
}

void link_arrange_editor_commands() noexcept {}

JAGE_EDITOR_COMMAND("transform.align", "Align", "Entity", "", "aligns the selection on X, Y or Z to min, centre, max or the primary object; skips locked objects and names them; one undo step", kAlign, &transform_align, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.distribute", "Distribute", "Entity", "", "distributes the selection evenly on X, Y or Z by position or by gaps between drawn bounds; skips locked objects and names them; one undo step", kDistribute, &transform_distribute, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.align_to_view", "Align to View", "Entity", "Cmd+Shift+F", "moves and turns the selected object or camera to match the Scene view (copying fov onto Camera components); skips locked objects and names them; one undo step", kAlignToView, &transform_align_to_view, true, true, true, None);
JAGE_EDITOR_COMMAND("view.to_selection", "View to Selection", "View", "", "moves and turns the Scene view to match the selected camera or object (copying a Camera component's fov)", kViewToSelection, &view_to_selection, true, true, false, None);

}  // namespace jage::editor
