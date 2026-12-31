// Each Decal Projector tool makes one undoable scene edit.
#include <cmath>
#include <string>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct V3 { double x = 0, y = 0, z = 0; };
bool read_v(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}
Value vec(const double* v, std::size_t n) { Array a; for (std::size_t i = 0; i < n; ++i) a.emplace_back(Value(v[i])); return Value(std::move(a)); }
// a factor argument: a number (every axis) or [x, y, z]
bool factor_arg(const CommandArgs& a, double* f) {
    const Value* v = a.get("factor");
    if (v != nullptr && v->is_number()) { f[0] = f[1] = f[2] = v->as_double(); }
    else if (!read_v(v, f, 3)) return false;
    return f[0] > 0 && f[1] > 0 && f[2] > 0;
}

// the selected (or given) entity's DecalProjector as JSON, with its defaults for absent fields
struct Target { scene::LocalId id; const Value* projector = nullptr; const Value* transform = nullptr; };
bool find_target(Session& s, const CommandArgs& a, Target& t, std::string& error) {
    if (s.active() == nullptr) { error = "no active scene"; return false; }
    const std::string id = a.str("id");
    t.id = id.empty() || id == "primary" ? s.primary() : scene::LocalId::parse(id);
    const scene::Entity* e = s.active()->doc->find(t.id);
    if (e == nullptr) { error = "no entity " + id; return false; }
    const auto it = e->components.find("DecalProjector");
    if (it == e->components.end()) { error = "the entity has no DecalProjector"; return false; }
    t.projector = &it->second;
    const auto tr = e->components.find("Transform");
    t.transform = tr == e->components.end() ? nullptr : &tr->second;
    return true;
}
struct Projector { double size[3] = {1, 1, 1}, pivot[3] = {0, 0, -0.5}, uv_scale[2] = {1, 1}, uv_bias[2] = {0, 0}; bool inherit = false; };
Projector read_projector(const Value& v) {
    Projector p;
    (void)read_v(v.find("size"), p.size, 3);
    (void)read_v(v.find("pivot"), p.pivot, 3);
    (void)read_v(v.find("uv_scale"), p.uv_scale, 2);
    (void)read_v(v.find("uv_bias"), p.uv_bias, 2);
    const Value* m = v.find("scale_mode");
    p.inherit = m != nullptr && m->type() == Type::String && m->as_string() == "InheritFromHierarchy";
    return p;
}
CommandResult apply(Session& s, const Target& t, std::vector<scene::Command> edits) {
    const scene::Result r = s.apply(scene::cmd_batch(std::move(edits)));
    if (!r.ok) return CommandResult::fail(r.reason);
    const scene::Entity* e = s.active()->doc->find(t.id);
    Object o;
    o.emplace_back("id", Value(t.id.str()));
    if (e != nullptr) { const auto it = e->components.find("DecalProjector"); if (it != e->components.end()) o.emplace_back("DecalProjector", it->second); }
    return CommandResult::success(Value(std::move(o)));
}

// Scale: size and pivot times the factor (the box grows about the pivot point), the uv unchanged
CommandResult decal_scale(Session& s, const CommandArgs& a) {
    Target t;
    std::string error;
    if (!find_target(s, a, t, error)) return CommandResult::fail(error);
    double f[3];
    if (!factor_arg(a, f)) return CommandResult::fail("factor: a positive number or [x, y, z]");
    Projector p = read_projector(*t.projector);
    for (int i = 0; i < 3; ++i) { p.size[i] *= f[i]; p.pivot[i] *= f[i]; }
    return apply(s, t, {scene::cmd_set_property(t.id, "DecalProjector", "size", vec(p.size, 3)), scene::cmd_set_property(t.id, "DecalProjector", "pivot", vec(p.pivot, 3))});
}

// Crop: the box grows, the texture keeps its place on the surfaces (uv scale and bias compensate)
CommandResult decal_crop(Session& s, const CommandArgs& a) {
    Target t;
    std::string error;
    if (!find_target(s, a, t, error)) return CommandResult::fail(error);
    double f[3];
    if (!factor_arg(a, f)) return CommandResult::fail("factor: a positive number or [x, y, z]");
    Projector p = read_projector(*t.projector);
    for (int i = 0; i < 2; ++i) {
        // uv(q) = ((q - pivot) / size + 0.5) * scale + bias stays put when scale grows with size and bias compensates
        const double centred = 0.5 - p.pivot[i] / p.size[i];
        p.uv_bias[i] += centred * p.uv_scale[i] * (1.0 - f[i]);
        p.uv_scale[i] *= f[i];
    }
    for (int i = 0; i < 3; ++i) { p.size[i] *= f[i]; p.pivot[i] *= f[i]; }
    return apply(s, t, {scene::cmd_set_property(t.id, "DecalProjector", "size", vec(p.size, 3)), scene::cmd_set_property(t.id, "DecalProjector", "pivot", vec(p.pivot, 3)),
                        scene::cmd_set_property(t.id, "DecalProjector", "uv_scale", vec(p.uv_scale, 2)), scene::cmd_set_property(t.id, "DecalProjector", "uv_bias", vec(p.uv_bias, 2))});
}

// Pivot / UV: the pivot point moves by `delta` in the entity's frame, the box stays, the texture moves with it
CommandResult decal_pivot(Session& s, const CommandArgs& a) {
    Target t;
    std::string error;
    if (!find_target(s, a, t, error)) return CommandResult::fail(error);
    double d[3];
    if (!read_v(a.get("delta"), d, 3)) return CommandResult::fail("delta: [x, y, z] in the entity's frame");
    Projector p = read_projector(*t.projector);
    double position[3] = {0, 0, 0}, rotation[4] = {0, 0, 0, 1}, scale[3] = {1, 1, 1};
    if (t.transform != nullptr) { (void)read_v(t.transform->find("position"), position, 3); (void)read_v(t.transform->find("rotation"), rotation, 4); (void)read_v(t.transform->find("scale"), scale, 3); }
    // the delta in the parent's frame: the entity's rotation (and its scale when the box inherits it)
    double v[3] = {d[0] * (p.inherit ? scale[0] : 1.0), d[1] * (p.inherit ? scale[1] : 1.0), d[2] * (p.inherit ? scale[2] : 1.0)};
    const double qx = rotation[0], qy = rotation[1], qz = rotation[2], qw = rotation[3];
    const double tx = 2 * (qy * v[2] - qz * v[1]), ty = 2 * (qz * v[0] - qx * v[2]), tz = 2 * (qx * v[1] - qy * v[0]);
    const double moved[3] = {v[0] + qw * tx + (qy * tz - qz * ty), v[1] + qw * ty + (qz * tx - qx * tz), v[2] + qw * tz + (qx * ty - qy * tx)};
    for (int i = 0; i < 3; ++i) { position[i] += moved[i]; p.pivot[i] -= d[i]; }
    for (int i = 0; i < 2; ++i) p.uv_bias[i] -= d[i] / p.size[i] * p.uv_scale[i];
    return apply(s, t, {scene::cmd_set_property(t.id, "Transform", "position", vec(position, 3)), scene::cmd_set_property(t.id, "DecalProjector", "pivot", vec(p.pivot, 3)),
                        scene::cmd_set_property(t.id, "DecalProjector", "uv_bias", vec(p.uv_bias, 2))});
}

constexpr CommandParam kDecalFactor[] = {{"id", "string", "local id of the entity with the DecalProjector (default: the primary selection)", false}, {"factor", "any", "a positive number or [x, y, z]", true}};
constexpr CommandParam kDecalPivot[] = {{"id", "string", "local id of the entity with the DecalProjector (default: the primary selection)", false}, {"delta", "array", "[x, y, z]: the pivot point's move in the entity's frame", true}};
}  // namespace

void link_decal_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("decal.scale", "Scale Decal", "Entity", "", "Scale the projector box and its decal about the pivot, keeping the UV mapping on the box.", kDecalFactor, &decal_scale, true, true, true, None);
JAGE_EDITOR_COMMAND("decal.crop", "Crop Decal", "Entity", "", "Resize the projector box about the pivot, keeping the texture fixed on the surface.", kDecalFactor, &decal_crop, true, true, true, None);
JAGE_EDITOR_COMMAND("decal.pivot", "Move Decal Pivot", "Entity", "", "Move the pivot and texture together while keeping the projector box in place.", kDecalPivot, &decal_pivot, true, true, true, None);
