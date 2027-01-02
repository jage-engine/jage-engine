#include "scene_2d_overlay.hpp"
#include "gizmo_batches.hpp"
#include "tile_palette.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct GuidesState final : CommandState {
    std::vector<SnapGuide2D> guides;
};

struct OverlayEntityCache final : CommandState {
    const scene::Document* doc = nullptr;
    std::uint64_t doc_rev = ~std::uint64_t{0};
    bool playing = false;
    bool mode_2d = false;
    std::vector<scene::LocalId> colliders;
    std::vector<scene::LocalId> lights;
    std::vector<scene::LocalId> occluders;
    std::vector<scene::LocalId> cameras;
    std::size_t last_scanned = 0;
};

OverlayEntityCache& overlay_entity_cache(Session& s) {
    const std::string key = s.seat() != nullptr ? "editor.scene_2d_overlay_cache:" + s.seat()->name : std::string("editor.scene_2d_overlay_cache");
    std::unique_ptr<CommandState>& slot = s.command_state(key);
    if (slot == nullptr) slot = std::make_unique<OverlayEntityCache>();
    return static_cast<OverlayEntityCache&>(*slot);
}

const OverlayEntityCache* find_overlay_entity_cache(const Session& s) noexcept {
    const std::string key = s.seat() != nullptr ? "editor.scene_2d_overlay_cache:" + s.seat()->name : std::string("editor.scene_2d_overlay_cache");
    return static_cast<const OverlayEntityCache*>(s.find_command_state(key));
}

GuidesState& guides_state(Session& s) {
    const std::string key = s.seat() != nullptr ? "editor.scene_2d_guides:" + s.seat()->name : std::string("editor.scene_2d_guides");
    std::unique_ptr<CommandState>& slot = s.command_state(key);
    if (slot == nullptr) slot = std::make_unique<GuidesState>();
    return static_cast<GuidesState&>(*slot);
}

const scene::Document* shown_doc(const Session& s) noexcept {
    if (s.playing()) return const_cast<Session&>(s).play_document();
    const OpenDocument* d = s.active();
    return d != nullptr ? d->doc.get() : nullptr;
}

struct Aff2D {
    double m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
};

Aff2D mul_aff(const Aff2D& a, const Aff2D& b) noexcept {
    Aff2D r;
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row)
            r.m[col * 3 + row] = a.m[0 * 3 + row] * b.m[col * 3 + 0] + a.m[1 * 3 + row] * b.m[col * 3 + 1] + a.m[2 * 3 + row] * b.m[col * 3 + 2];
    }
    for (int row = 0; row < 3; ++row)
        r.m[9 + row] = a.m[0 * 3 + row] * b.m[9] + a.m[1 * 3 + row] * b.m[10] + a.m[2 * 3 + row] * b.m[11] + a.m[9 + row];
    return r;
}

bool read_doubles(const Value* v, std::size_t n, double* out) noexcept {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = v->as_array()[i].as_double();
    }
    return true;
}

Aff2D local_aff(const scene::Entity& e) noexcept {
    Aff2D out;
    if (const auto af = e.components.find("AffineTransform"); af != e.components.end()) {
        double m[12];
        if (scene::read_affine_json(af->second, m)) {
            for (int i = 0; i < 12; ++i) out.m[i] = m[i];
            return out;
        }
    }
    const auto tr = e.components.find("Transform");
    if (tr == e.components.end()) return out;
    double t[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1}, sc[3] = {1, 1, 1};
    (void)read_doubles(tr->second.find("position"), 3, t);
    (void)read_doubles(tr->second.find("rotation"), 4, q);
    (void)read_doubles(tr->second.find("scale"), 3, sc);
    const double qlen = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    const double x = qlen > 1e-12 ? q[0] / qlen : 0.0;
    const double y = qlen > 1e-12 ? q[1] / qlen : 0.0;
    const double z = qlen > 1e-12 ? q[2] / qlen : 0.0;
    const double w = qlen > 1e-12 ? q[3] / qlen : 1.0;
    out.m[0] = (1.0 - 2.0 * (y * y + z * z)) * sc[0];
    out.m[1] = (2.0 * (x * y + z * w)) * sc[0];
    out.m[2] = (2.0 * (x * z - y * w)) * sc[0];
    out.m[3] = (2.0 * (x * y - z * w)) * sc[1];
    out.m[4] = (1.0 - 2.0 * (x * x + z * z)) * sc[1];
    out.m[5] = (2.0 * (y * z + x * w)) * sc[1];
    out.m[6] = (2.0 * (x * z + y * w)) * sc[2];
    out.m[7] = (2.0 * (y * z - x * w)) * sc[2];
    out.m[8] = (1.0 - 2.0 * (x * x + y * y)) * sc[2];
    out.m[9] = t[0]; out.m[10] = t[1]; out.m[11] = t[2];
    return out;
}

Aff2D world_aff(const scene::Document& doc, scene::LocalId id) noexcept {
    std::vector<scene::LocalId> chain;
    for (scene::LocalId cur = id; cur.valid() && chain.size() < 128; ) {
        const scene::Entity* e = doc.find(cur);
        if (e == nullptr) break;
        chain.push_back(cur);
        cur = e->parent;
    }
    Aff2D m;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (const scene::Entity* e = doc.find(*it)) m = mul_aff(m, local_aff(*e));
    }
    return m;
}

bool sprite_local_corners_from_info(const Value& component, const assets::SpriteInfo* info, double out[4]) noexcept {
    double w = 1.0, h = 1.0, piv_x = 0.5, piv_y = 0.5;
    if (info != nullptr) {
        const double ppu = info->pixels_per_unit > 0.0f ? static_cast<double>(info->pixels_per_unit) : 100.0;
        w = static_cast<double>(info->def.rect.width) / ppu;
        h = static_cast<double>(info->def.rect.height) / ppu;
        piv_x = static_cast<double>(info->def.pivot.x);
        piv_y = static_cast<double>(info->def.pivot.y);
    }
    const Value* mode = component.find("draw_mode");
    const Value* size = component.find("size");
    if (mode != nullptr && mode->type() == Type::String && mode->as_string() != "Simple" && size != nullptr && size->type() == Type::Array && size->as_array().size() >= 2) {
        if (size->as_array()[0].is_number() && size->as_array()[0].as_double() > 0.0) w = size->as_array()[0].as_double();
        if (size->as_array()[1].is_number() && size->as_array()[1].as_double() > 0.0) h = size->as_array()[1].as_double();
    }
    out[0] = -piv_x * w;
    out[1] = -piv_y * h;
    out[2] = out[0] + w;
    out[3] = out[1] + h;
    return w > 0.0 && h > 0.0;
}

bool sprite_local_corners(Session& s, const Value& component, double out[4]) {
    const Value* ref = component.find("sprite");
    const assets::AssetId sprite = ref != nullptr && ref->type() == Type::String ? assets::AssetId::parse(ref->as_string()) : assets::AssetId{};
    assets::SpriteInfo info;
    bool ok = false;
    if (sprite.valid() && s.assets() != nullptr) {
        const auto lock = s.asset_lock();
        ok = assets::read_sprite(*s.assets(), sprite, info);
    }
    return sprite_local_corners_from_info(component, ok ? &info : nullptr, out);
}

void draw_pill(ui::DrawList& out, const ui::Rect& clip, float x, float y, const std::string& text, const ui::Color& bg, const ui::Color& fg) {
    const ui::FontSet* fonts = out.paint_fonts();
    if (fonts == nullptr || text.empty()) return;
    ui::TextStyle style;
    style.font_size = 11.0f;
    const ui::TextBlock block = ui::layout_text(text, style, *fonts);
    const float pw = block.width + 10.0f;
    const float ph = std::max(16.0f, block.height + 4.0f);
    const float px = std::clamp(x, clip.x + 4.0f, std::max(clip.x + 4.0f, clip.x + clip.width - pw - 4.0f));
    const float py = std::clamp(y, clip.y + 4.0f, std::max(clip.y + 4.0f, clip.y + clip.height - ph - 4.0f));
    const float radii[4] = {3.0f, 3.0f, 3.0f, 3.0f};
    out.rect(ui::Rect{px, py, pw, ph}, bg, radii);
    out.text(block, *fonts, px + 5.0f, py + 2.0f, fg, style.font_size);
}

constexpr double kPiD = 3.14159265358979323846;

double read_num(const Value& obj, std::string_view key, double fallback) noexcept {
    if (const Value* v = obj.find(key); v != nullptr && v->is_number() && std::isfinite(v->as_double())) return v->as_double();
    return fallback;
}

bool read_bool(const Value& obj, std::string_view key, bool fallback) noexcept {
    if (const Value* v = obj.find(key); v != nullptr && v->type() == Type::Bool) return v->as_bool();
    return fallback;
}

int read_light2d_kind(const Value& obj) noexcept {
    if (const Value* v = obj.find("kind")) {
        if (v->type() == Type::String) {
            if (v->as_string() == "Spot") return 1;
            if (v->as_string() == "Directional") return 2;
            return 0;
        }
        if (v->is_number()) return std::clamp(core::saturate_cast<int>(std::round(v->as_double())), 0, 2);
    }
    return 0;
}

scene::LocalId resolve_entity_ref(const scene::Document& doc, const Value* ref) noexcept {
    if (ref == nullptr || ref->type() != Type::String || ref->as_string().empty()) return {};
    const std::string& text = ref->as_string();
    const scene::LocalId lid = scene::LocalId::parse(text);
    if (lid.valid() && doc.find(lid) != nullptr) return lid;
    std::uint64_t stable = 0;
    if (scene::parse_stable_ref(text, stable)) {
        for (const scene::LocalId id : doc.all()) {
            const scene::Entity* e = doc.find(id);
            if (e != nullptr && e->stable == stable) return id;
        }
    }
    return {};
}

void add_dashed_line(GizmoRecorder& r, schema::Vec3 a, schema::Vec3 b, float width, const ui::Color& col, double step_hint) {
    const double dx = static_cast<double>(b.x) - static_cast<double>(a.x);
    const double dy = static_cast<double>(b.y) - static_cast<double>(a.y);
    const double dz = static_cast<double>(b.z) - static_cast<double>(a.z);
    const double len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len < 1e-5) return;
    const double step = std::max(1e-4, step_hint);
    const int dashes = std::clamp(core::saturate_cast<int>(std::round(len / step)), 2, 32);
    const double inv = 1.0 / static_cast<double>(dashes);
    const double ax = static_cast<double>(a.x), ay = static_cast<double>(a.y), az = static_cast<double>(a.z);
    for (int i = 0; i < dashes; ++i) {
        const double t0 = static_cast<double>(i) * inv;
        const double t1 = std::min(1.0, t0 + inv * 0.6);
        const schema::Vec3 p0{static_cast<float>(ax + dx * t0), static_cast<float>(ay + dy * t0), static_cast<float>(az + dz * t0)};
        const schema::Vec3 p1{static_cast<float>(ax + dx * t1), static_cast<float>(ay + dy * t1), static_cast<float>(az + dz * t1)};
        r.add(GizmoKind::Line, p0, p1, {}, width, col);
    }
}

bool has_one_way_body_2d(const scene::Document& doc, const scene::Entity& e) noexcept {
    if (const auto b = e.components.find("Body2D"); b != e.components.end()) return read_bool(b->second, "one_way", false);
    for (scene::LocalId cur = e.parent; cur.valid(); ) {
        const scene::Entity* p = doc.find(cur);
        if (p == nullptr) break;
        if (const auto b = p->components.find("Body2D"); b != p->components.end()) return read_bool(b->second, "one_way", false);
        if (p->components.contains("RigidBody")) break;
        cur = p->parent;
    }
    return false;
}

bool has_body_2d_context(const scene::Document& doc, const scene::Entity& e) noexcept {
    if (e.components.contains("Body2D")) return true;
    for (scene::LocalId cur = e.parent; cur.valid(); ) {
        const scene::Entity* p = doc.find(cur);
        if (p == nullptr) break;
        if (p->components.contains("Body2D")) return true;
        if (p->components.contains("RigidBody")) break;
        cur = p->parent;
    }
    return false;
}

struct Light2DInfo {
    int kind = 0;
    double ox = 0.0, oy = 0.0, oz = 0.0;
    double range = 6.0;
    double cone = 60.0;
    double ldx = 0.0, ldy = -1.0;
    double wdx = 0.0, wdy = -1.0;
    double world_xy[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    ui::Color color = ui::Color::rgba(1.0f, 0.88f, 0.45f, 1.0f);
};

Light2DInfo read_light2d_info(const scene::Document& doc, scene::LocalId id, const Value& comp) noexcept {
    Light2DInfo out;
    out.kind = read_light2d_kind(comp);
    out.range = std::max(0.001, read_num(comp, "range", 6.0));
    out.cone = std::clamp(read_num(comp, "cone", 60.0), 1.0, 179.0);
    double dir[2] = {0.0, -1.0};
    (void)read_doubles(comp.find("direction"), 2, dir);
    out.ldx = dir[0];
    out.ldy = dir[1];
    const Aff2D wm = world_aff(doc, id);
    out.ox = wm.m[9];
    out.oy = wm.m[10];
    out.oz = wm.m[11];
    out.world_xy[0] = wm.m[0]; out.world_xy[1] = wm.m[1];
    out.world_xy[2] = wm.m[3]; out.world_xy[3] = wm.m[4];
    out.world_xy[4] = wm.m[9]; out.world_xy[5] = wm.m[10];
    const double wx = dir[0] * wm.m[0] + dir[1] * wm.m[3];
    const double wy = dir[0] * wm.m[1] + dir[1] * wm.m[4];
    const double wlen = std::hypot(wx, wy);
    if (wlen > 1e-8) { out.wdx = wx / wlen; out.wdy = wy / wlen; }
    double col[4] = {1.0, 0.92, 0.55, 1.0};
    if (read_doubles(comp.find("color"), 3, col)) {
        out.color = ui::Color::rgba(std::clamp(static_cast<float>(col[0]), 0.15f, 1.0f),
                                    std::clamp(static_cast<float>(col[1]), 0.15f, 1.0f),
                                    std::clamp(static_cast<float>(col[2]), 0.15f, 1.0f), 1.0f);
    }
    return out;
}

struct Camera2DGeom {
    double cx = 0.0, cy = 0.0, cz = 0.0;
    double ppu = 16.0;
    double ref_w = 640.0, ref_h = 360.0;
    double hw = 20.0, hh = 11.25;
    double offset[2] = {0.0, 0.0};
    double off_base[2] = {0.0, 0.0};
    double margins[4] = {0.0, 0.0, 0.0, 0.0};
    bool has_target = false;
};

Camera2DGeom read_camera2d_geom(const scene::Document& doc, scene::LocalId id, const Value& comp) noexcept {
    Camera2DGeom g;
    const Aff2D wm = world_aff(doc, id);
    g.cx = wm.m[9]; g.cy = wm.m[10]; g.cz = wm.m[11];
    g.ppu = std::clamp(read_num(comp, "pixels_per_unit", 16.0), 0.01, 65536.0);
    g.ref_w = std::clamp(std::round(read_num(comp, "reference_width", 640.0)), 1.0, 16384.0);
    g.ref_h = std::clamp(std::round(read_num(comp, "reference_height", 360.0)), 1.0, 16384.0);
    g.hw = (g.ref_w / g.ppu) * 0.5;
    g.hh = (g.ref_h / g.ppu) * 0.5;
    (void)read_doubles(comp.find("offset"), 2, g.offset);
    (void)read_doubles(comp.find("margins"), 4, g.margins);
    for (double& mv : g.margins) mv = std::max(0.0, mv);
    g.off_base[0] = g.cx;
    g.off_base[1] = g.cy;
    if (const scene::LocalId tid = resolve_entity_ref(doc, comp.find("target")); tid.valid()) {
        const Aff2D twm = world_aff(doc, tid);
        g.off_base[0] = twm.m[9];
        g.off_base[1] = twm.m[10];
        g.has_target = true;
    }
    return g;
}

bool read_tile_layer(const scene::Entity& e, float origin[2], float& cell_size) noexcept {
    const auto it = e.components.find("TileLayer2D");
    if (it == e.components.end()) return false;
    origin[0] = 0.0f; origin[1] = 0.0f;
    cell_size = 1.0f;
    if (const Value* o = it->second.find("origin"); o != nullptr && o->type() == Type::Array && o->as_array().size() >= 2) {
        if (o->as_array()[0].is_number()) origin[0] = static_cast<float>(o->as_array()[0].as_double());
        if (o->as_array()[1].is_number()) origin[1] = static_cast<float>(o->as_array()[1].as_double());
    }
    if (const Value* c = it->second.find("cell_size"); c != nullptr && c->is_number() && c->as_double() >= 0.001)
        cell_size = static_cast<float>(c->as_double());
    return true;
}

std::string format_trim(double v) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.2f", v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

bool entity_local_base_size_2d(Session& s, const scene::Entity& e, double out_base[2], bool& sliced_or_tiled) {
    sliced_or_tiled = false;
    out_base[0] = 1.0;
    out_base[1] = 1.0;
    const auto sr = e.components.find("SpriteRenderer");
    if (sr == e.components.end()) return false;
    const Value* mode = sr->second.find("draw_mode");
    if (mode != nullptr && mode->type() == Type::String && (mode->as_string() == "Sliced" || mode->as_string() == "Tiled")) {
        sliced_or_tiled = true;
        double sz[2] = {1.0, 1.0};
        (void)read_doubles(sr->second.find("size"), 2, sz);
        out_base[0] = std::max(1e-4, sz[0]);
        out_base[1] = std::max(1e-4, sz[1]);
        return true;
    }
    double c[4] = {-0.5, -0.5, 0.5, 0.5};
    if (sprite_local_corners(s, sr->second, c)) {
        out_base[0] = std::max(1e-4, c[2] - c[0]);
        out_base[1] = std::max(1e-4, c[3] - c[1]);
    }
    return true;
}

bool set_entity_rect_sizes_2d(Session& s, scene::LocalId id, bool has_w, float w_m, bool has_h, float h_m, std::string& error) {
    if (!has_w && !has_h) return true;
    if ((has_w && (!std::isfinite(w_m) || !(w_m > 1e-4f))) || (has_h && (!std::isfinite(h_m) || !(h_m > 1e-4f)))) {
        error = "size must be a positive number";
        return false;
    }
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) { error = "no active scene"; return false; }
    const scene::Entity* e = doc->find(id);
    if (e == nullptr) { error = "entity not found"; return false; }
    double base[2] = {1.0, 1.0};
    bool sliced = false;
    const bool has_sr = entity_local_base_size_2d(s, *e, base, sliced);
    if (has_sr && sliced) {
        double sz[2] = {base[0], base[1]};
        if (has_w) sz[0] = static_cast<double>(w_m);
        if (has_h) sz[1] = static_cast<double>(h_m);
        const scene::Result r = s.apply(scene::cmd_set_property(id, "SpriteRenderer", "size", Value(Array{Value(sz[0]), Value(sz[1])})));
        if (!r.ok) { error = r.reason; return false; }
        return true;
    }
    const auto tr = e->components.find("Transform");
    if (tr == e->components.end()) { error = "entity has no Transform"; return false; }
    double sc[3] = {1.0, 1.0, 1.0};
    (void)read_doubles(tr->second.find("scale"), 3, sc);
    if (has_w) sc[0] = std::copysign(static_cast<double>(w_m) / base[0], sc[0] == 0.0 ? 1.0 : sc[0]);
    if (has_h) sc[1] = std::copysign(static_cast<double>(h_m) / base[1], sc[1] == 0.0 ? 1.0 : sc[1]);
    const scene::Result r = s.apply(scene::cmd_set_property(id, "Transform", "scale", Value(Array{Value(sc[0]), Value(sc[1]), Value(sc[2])})));
    if (!r.ok) { error = r.reason; return false; }
    return true;
}

CommandResult rect_size_command(Session& s, const CommandArgs& a) {
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return CommandResult::fail("no active scene");
    const std::string id_str = a.str("id");
    const scene::LocalId id = id_str.empty() ? s.primary() : scene::LocalId::parse(id_str);
    if (!id.valid() || doc->find(id) == nullptr) return CommandResult::fail("no entity selected");
    const std::string unit = a.str("unit", "m");
    if (unit != "m" && unit != "px") return CommandResult::fail("unit must be m or px");
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    const Value* wv = a.get("width");
    const Value* hv = a.get("height");
    const bool has_w = wv != nullptr;
    const bool has_h = hv != nullptr;
    float w_m = 0.0f, h_m = 0.0f;
    if (has_w) {
        if (!wv->is_number() || !std::isfinite(wv->as_double()) || !(wv->as_double() > 0.0)) return CommandResult::fail("width must be a positive number");
        w_m = static_cast<float>(unit == "px" ? (wv->as_double() / static_cast<double>(info.ppu)) : wv->as_double());
    }
    if (has_h) {
        if (!hv->is_number() || !std::isfinite(hv->as_double()) || !(hv->as_double() > 0.0)) return CommandResult::fail("height must be a positive number");
        h_m = static_cast<float>(unit == "px" ? (hv->as_double() / static_cast<double>(info.ppu)) : hv->as_double());
    }
    std::string error;
    if ((has_w || has_h) && !set_entity_rect_sizes_2d(s, id, has_w, w_m, has_h, h_m, error)) return CommandResult::fail(error);
    float out_m[2] = {0.0f, 0.0f}, out_px[2] = {0.0f, 0.0f};
    if (!entity_rect_size_2d(s, id, out_m, out_px)) return CommandResult::fail("entity has no Transform");
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("width_m", Value(static_cast<double>(out_m[0])));
    o.emplace_back("height_m", Value(static_cast<double>(out_m[1])));
    o.emplace_back("width_px", Value(static_cast<double>(out_px[0])));
    o.emplace_back("height_px", Value(static_cast<double>(out_px[1])));
    o.emplace_back("pixels_per_unit", Value(static_cast<double>(info.ppu)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kRectSize[] = {
    {"id", "string", "entity id (default: the primary selection)", false},
    {"width", "number", "new local width in unit (positive)", false},
    {"height", "number", "new local height in unit (positive)", false},
    {"unit", "string", "m (metres, default) or px (artwork pixels from Camera2D pixels_per_unit)", false},
};

}  // namespace

void link_scene_2d_commands() noexcept {}

Scene2DCameraInfo scene_2d_camera_info(const Session& s) {
    Scene2DCameraInfo out;
    if (s.has_project() && s.project()->settings().type() == Type::Object) {
        if (const Value* sp = s.project()->settings().find("sprites"); sp != nullptr && sp->type() == Type::Object) {
            if (const Value* np = sp->find("new_pictures"); np != nullptr && np->type() == Type::Object) {
                if (const Value* v = np->find("pixels_per_unit"); v != nullptr && v->is_number() && v->as_double() > 0.0)
                    out.ppu = std::clamp(static_cast<float>(v->as_double()), 0.01f, 65536.0f);
            }
        }
    }
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return out;
    bool found_main = false;
    for (const scene::LocalId id : doc->all()) {
        const scene::Entity* e = doc->find(id);
        if (e == nullptr) continue;
        const auto c2 = e->components.find("Camera2D");
        if (c2 == e->components.end()) continue;
        bool is_main = false;
        if (const auto cam = e->components.find("Camera"); cam != e->components.end()) {
            if (const Value* m = cam->second.find("main"); m != nullptr && m->type() == Type::Bool) is_main = m->as_bool();
        }
        if (out.has_camera && found_main && !is_main) continue;
        out.has_camera = true;
        out.id = id;
        found_main = found_main || is_main;
        if (const Value* v = c2->second.find("pixels_per_unit"); v != nullptr && v->is_number() && v->as_double() > 0.0)
            out.ppu = std::clamp(static_cast<float>(v->as_double()), 0.01f, 65536.0f);
        if (const Value* v = c2->second.find("reference_width"); v != nullptr && v->is_number() && v->as_double() >= 1.0)
            out.ref_w = std::clamp(core::saturate_cast<std::uint32_t>(std::round(v->as_double())), 1u, 16384u);
        if (const Value* v = c2->second.find("reference_height"); v != nullptr && v->is_number() && v->as_double() >= 1.0)
            out.ref_h = std::clamp(core::saturate_cast<std::uint32_t>(std::round(v->as_double())), 1u, 16384u);
        if (const Value* v = c2->second.find("integer_scale"); v != nullptr && v->type() == Type::Bool)
            out.integer_scale = v->as_bool();
        if (const Value* v = c2->second.find("pixel_snap"); v != nullptr && v->type() == Type::Bool)
            out.pixel_snap = v->as_bool();
        const Aff2D wm = world_aff(*doc, id);
        out.pos[0] = static_cast<float>(wm.m[9]);
        out.pos[1] = static_cast<float>(wm.m[10]);
        if (is_main) break;
    }
    return out;
}

GamePixelsCamera game_pixels_camera(Session& s, std::uint32_t view_px_w, std::uint32_t view_px_h, const float* live_cam_pos) {
    GamePixelsCamera out;
    out.view_camera = s.camera;
    if (!game_pixels_active(s)) return out;
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    out.info = info;
    if (!info.has_camera) return out;
    const std::uint32_t vw = std::max(8u, view_px_w);
    const std::uint32_t vh = std::max(8u, view_px_h);
    std::uint32_t pw = vw, ph = vh;
    (void)resolve_game_pixels_preset_size(s, vw, vh, pw, ph);
    const double fit = std::min(static_cast<double>(pw) / static_cast<double>(info.ref_w), static_cast<double>(ph) / static_cast<double>(info.ref_h));
    const double base_scale = info.integer_scale && fit >= 1.0 ? std::floor(fit) : fit;
    const double scale = s.view_game_pixels_zoom > 0 ? static_cast<double>(s.view_game_pixels_zoom) : std::max(1e-4, base_scale);
    const double ppu = static_cast<double>(info.ppu);
    const double raw_cx = live_cam_pos != nullptr ? static_cast<double>(live_cam_pos[0]) : static_cast<double>(info.pos[0]);
    const double raw_cy = live_cam_pos != nullptr ? static_cast<double>(live_cam_pos[1]) : static_cast<double>(info.pos[1]);
    const double cam_x = info.pixel_snap ? std::round(raw_cx * ppu) / ppu : raw_cx;
    const double cam_y = info.pixel_snap ? std::round(raw_cy * ppu) / ppu : raw_cy;
    const double pan_x = std::round((static_cast<double>(s.camera.x) - cam_x) * ppu) / ppu;
    const double pan_y = std::round((static_cast<double>(s.camera.y) - cam_y) * ppu) / ppu;
    const std::uint32_t rw = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(info.ref_w) * scale)));
    const std::uint32_t rh = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(info.ref_h) * scale)));
    const std::int64_t diff_w = static_cast<std::int64_t>(vw) - static_cast<std::int64_t>(rw);
    const std::int64_t diff_h = static_cast<std::int64_t>(vh) - static_cast<std::int64_t>(rh);
    const double odd_x = (diff_w & 1) != 0 ? (0.5 / (scale * ppu)) : 0.0;
    const double odd_y = (diff_h & 1) != 0 ? (-0.5 / (scale * ppu)) : 0.0;
    out.active = true;
    out.scale = scale;
    out.base_scale = base_scale;
    out.preset_w = pw;
    out.preset_h = ph;
    out.frame_px_w = rw;
    out.frame_px_h = rh;
    out.cam_pos[0] = static_cast<float>(cam_x);
    out.cam_pos[1] = static_cast<float>(cam_y);
    out.view_camera = s.camera;
    out.view_camera.x = static_cast<float>(cam_x + pan_x + odd_x);
    out.view_camera.y = static_cast<float>(cam_y + pan_y + odd_y);
    out.view_camera.yaw = 0.0f;
    out.view_camera.pitch = 0.0f;
    out.view_camera.orthographic = true;
    out.view_camera.mode_2d = true;
    out.view_camera.ortho_size = std::clamp(static_cast<float>(static_cast<double>(vh) * 0.5 / (scale * ppu)), 0.05f, 5000.0f);
    return out;
}

Camera effective_scene_camera(Session& s, float width_pts, float height_pts) {
    if (!game_pixels_active(s)) return s.camera;
    const float dpi = std::max(0.5f, scene_view(s).scale());
    const std::uint32_t px_w = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(std::max(1.0f, width_pts) * dpi)), 8u, 8192u);
    const std::uint32_t px_h = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(std::max(1.0f, height_pts) * dpi)), 8u, 8192u);
    const GamePixelsCamera gp = game_pixels_camera(s, px_w, px_h);
    return gp.active ? gp.view_camera : s.camera;
}

bool active_tile_layer_grid(const Session& s, float origin[2], float& cell_size, bool require_selected) {
    origin[0] = 0.0f; origin[1] = 0.0f;
    cell_size = 1.0f;
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return false;
    for (const scene::LocalId sid : s.selection()) {
        for (scene::LocalId cur = sid; cur.valid(); ) {
            const scene::Entity* e = doc->find(cur);
            if (e == nullptr) break;
            if (read_tile_layer(*e, origin, cell_size)) return true;
            cur = e->parent;
        }
    }
    if (require_selected) return false;
    for (const scene::LocalId id : doc->all()) {
        const scene::Entity* e = doc->find(id);
        if (e != nullptr && read_tile_layer(*e, origin, cell_size)) return true;
    }
    return false;
}

bool sprite_world_bounds_2d(Session& s, const scene::Document& doc, scene::LocalId id, double lo[2], double hi[2], double pivot[2]) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const auto it = e->components.find("SpriteRenderer");
    if (it == e->components.end()) return false;
    double c[4];
    if (!sprite_local_corners(s, it->second, c)) return false;
    const Aff2D wm = world_aff(doc, id);
    pivot[0] = wm.m[9];
    pivot[1] = wm.m[10];
    constexpr double kInf = std::numeric_limits<double>::infinity();
    lo[0] = lo[1] = kInf;
    hi[0] = hi[1] = -kInf;
    const double xs[2] = {c[0], c[2]}, ys[2] = {c[1], c[3]};
    for (int ix = 0; ix < 2; ++ix) {
        for (int iy = 0; iy < 2; ++iy) {
            const double wx = wm.m[0] * xs[ix] + wm.m[3] * ys[iy] + wm.m[9];
            const double wy = wm.m[1] * xs[ix] + wm.m[4] * ys[iy] + wm.m[10];
            lo[0] = std::min(lo[0], wx); lo[1] = std::min(lo[1], wy);
            hi[0] = std::max(hi[0], wx); hi[1] = std::max(hi[1], wy);
        }
    }
    return lo[0] <= hi[0] && lo[1] <= hi[1];
}

void collect_sprite_neighbours_2d(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& excluded_roots, const double view_lo[2], const double view_hi[2], std::vector<Neighbour2D>& out) {
    out.clear();
    const auto is_excluded = [&](scene::LocalId oid) {
        for (scene::LocalId cur = oid; cur.valid(); ) {
            for (const scene::LocalId root : excluded_roots) if (cur == root) return true;
            const scene::Entity* ce = doc.find(cur);
            cur = ce != nullptr ? ce->parent : scene::LocalId{};
        }
        return false;
    };
    const double pad = std::max(16.0, std::max(view_hi[0] - view_lo[0], view_hi[1] - view_lo[1]) * 2.0);
    struct Cand {
        scene::LocalId id;
        const scene::Entity* ent;
        const Value* sr;
        Aff2D wm;
        assets::AssetId sprite_id;
    };
    std::vector<Cand> cands;
    std::unordered_map<std::uint64_t, assets::SpriteInfo> sprite_cache;
    for (const scene::LocalId oid : doc.all()) {
        if (is_excluded(oid)) continue;
        if (mark_of(s.edit_marks.hidden, doc, oid) != Mark::None) continue;
        const scene::Entity* oe = doc.find(oid);
        if (oe == nullptr) continue;
        const auto sr = oe->components.find("SpriteRenderer");
        if (sr == oe->components.end()) continue;
        const Aff2D wm = world_aff(doc, oid);
        if (wm.m[9] < view_lo[0] - pad || wm.m[9] > view_hi[0] + pad || wm.m[10] < view_lo[1] - pad || wm.m[10] > view_hi[1] + pad) continue;
        const Value* ref = sr->second.find("sprite");
        const assets::AssetId sid = ref != nullptr && ref->type() == Type::String ? assets::AssetId::parse(ref->as_string()) : assets::AssetId{};
        if (sid.valid()) sprite_cache.try_emplace(sid.value);
        cands.push_back({oid, oe, &sr->second, wm, sid});
    }
    std::unordered_map<std::uint64_t, bool> sprite_ok;
    if (!sprite_cache.empty() && s.assets() != nullptr) {
        const auto lock = s.asset_lock();
        for (auto& [val, info] : sprite_cache) sprite_ok[val] = assets::read_sprite(*s.assets(), assets::AssetId{val}, info);
    }
    out.reserve(cands.size());
    for (const Cand& cand : cands) {
        const assets::SpriteInfo* info = nullptr;
        if (cand.sprite_id.valid()) {
            const auto ok_it = sprite_ok.find(cand.sprite_id.value);
            if (ok_it != sprite_ok.end() && ok_it->second) info = &sprite_cache[cand.sprite_id.value];
        }
        double c[4];
        if (!sprite_local_corners_from_info(*cand.sr, info, c)) continue;
        Neighbour2D n;
        n.name = cand.ent->name;
        n.pivot[0] = cand.wm.m[9];
        n.pivot[1] = cand.wm.m[10];
        constexpr double kInf = std::numeric_limits<double>::infinity();
        n.lo[0] = n.lo[1] = kInf;
        n.hi[0] = n.hi[1] = -kInf;
        const double xs[2] = {c[0], c[2]}, ys[2] = {c[1], c[3]};
        for (int ix = 0; ix < 2; ++ix) {
            for (int iy = 0; iy < 2; ++iy) {
                const double wx = cand.wm.m[0] * xs[ix] + cand.wm.m[3] * ys[iy] + cand.wm.m[9];
                const double wy = cand.wm.m[1] * xs[ix] + cand.wm.m[4] * ys[iy] + cand.wm.m[10];
                n.lo[0] = std::min(n.lo[0], wx); n.lo[1] = std::min(n.lo[1], wy);
                n.hi[0] = std::max(n.hi[0], wx); n.hi[1] = std::max(n.hi[1], wy);
            }
        }
        if (n.lo[0] <= n.hi[0] && n.lo[1] <= n.hi[1]) out.push_back(std::move(n));
    }
}

void snap_point_2d(const Session& s, double& x, double& y, double width_m, double height_m) noexcept {
    if (!s.camera.mode_2d) return;
    const double hw = width_m > 0.0 ? width_m * 0.5 : 0.0;
    const double hh = height_m > 0.0 ? height_m * 0.5 : 0.0;
    if (s.snap.cell) {
        float origin[2] = {0.0f, 0.0f};
        float cs = 1.0f;
        (void)active_tile_layer_grid(s, origin, cs, false);
        const double step = std::max(0.001, static_cast<double>(cs));
        x = static_cast<double>(origin[0]) + std::round((x - hw - static_cast<double>(origin[0])) / step) * step + hw;
        y = static_cast<double>(origin[1]) + std::round((y - hh - static_cast<double>(origin[1])) / step) * step + hh;
        return;
    }
    if (s.snap.pixel) {
        const double ppu = static_cast<double>(scene_2d_camera_info(s).ppu);
        x = std::round((x - hw) * ppu) / ppu + hw;
        y = std::round((y - hh) * ppu) / ppu + hh;
        return;
    }
    if (s.snap.enabled && s.snap.move > 0.0f) {
        const double step = static_cast<double>(s.snap.move);
        x = std::round(x / step) * step;
        y = std::round(y / step) * step;
    }
}

bool resolve_game_pixels_preset_size(Session& s, std::uint32_t view_w, std::uint32_t view_h, std::uint32_t& out_w, std::uint32_t& out_h) {
    const std::uint32_t fallback_w = std::max(8u, view_w);
    const std::uint32_t fallback_h = std::max(8u, view_h);
    const auto default_project_size = [&]() -> std::pair<std::uint32_t, std::uint32_t> {
        std::uint32_t pw = 1280, ph = 720;
        if (s.has_project() && s.project()->settings().type() == Type::Object) {
            if (const Value* pl = s.project()->settings().find("player"); pl != nullptr && pl->type() == Type::Object) {
                if (const Value* w = pl->find("default_width"); w != nullptr && w->is_number() && w->as_double() >= 8.0) pw = core::saturate_cast<std::uint32_t>(std::round(w->as_double()));
                if (const Value* h = pl->find("default_height"); h != nullptr && h->is_number() && h->as_double() >= 8.0) ph = core::saturate_cast<std::uint32_t>(std::round(h->as_double()));
            }
        }
        return {pw, ph};
    };
    const std::vector<GamePreset> list = game_view(s).presets();
    const GamePreset* found = nullptr;
    for (const GamePreset& p : list) if (p.name == s.view_game_pixels_preset) { found = &p; break; }
    if (found == nullptr && !list.empty()) found = &list.front();
    if (found == nullptr || found->kind == "free") { out_w = fallback_w; out_h = fallback_h; return true; }
    if (found->kind == "resolution") {
        if (found->width == 0 || found->height == 0) {
            const auto [pw, ph] = default_project_size();
            out_w = pw; out_h = ph;
            return true;
        }
        out_w = std::clamp(found->width, 8u, 8192u);
        out_h = std::clamp(found->height, 8u, 8192u);
        return true;
    }
    if (found->kind == "aspect" && found->width > 0 && found->height > 0) {
        const double ratio = static_cast<double>(found->width) / static_cast<double>(found->height);
        double w = static_cast<double>(fallback_w), h = static_cast<double>(fallback_h);
        if (w / std::max(1.0, h) > ratio) w = h * ratio;
        else h = w / ratio;
        out_w = std::clamp(core::saturate_cast<std::uint32_t>(std::round(w)), 8u, 8192u);
        out_h = std::clamp(core::saturate_cast<std::uint32_t>(std::round(h)), 8u, 8192u);
        return true;
    }
    out_w = fallback_w; out_h = fallback_h;
    return true;
}

void set_scene_2d_snap_guides(Session& s, std::vector<SnapGuide2D> guides) {
    guides_state(s).guides = std::move(guides);
}

void clear_scene_2d_snap_guides(Session& s) {
    guides_state(s).guides.clear();
}

const std::vector<SnapGuide2D>& scene_2d_snap_guides(Session& s) {
    return guides_state(s).guides;
}

float scene_2d_zoom_ratio(Session& s, float view_width_points, float view_height_points, float dpi_scale) {
    if (game_pixels_active(s)) {
        const std::uint32_t px_w = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(std::max(1.0f, view_width_points) * std::max(0.5f, dpi_scale))), 8u, 8192u);
        const std::uint32_t px_h = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(std::max(1.0f, view_height_points) * std::max(0.5f, dpi_scale))), 8u, 8192u);
        const GamePixelsCamera gp = game_pixels_camera(s, px_w, px_h);
        if (gp.active) return static_cast<float>(gp.scale);
    }
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    const float h_px = std::max(1.0f, view_height_points * std::max(0.5f, dpi_scale));
    return h_px / std::max(1e-4f, 2.0f * s.camera.ortho_size * info.ppu);
}

float scene_2d_ortho_for_zoom(const Session& s, float view_height_points, float dpi_scale, float zoom_ratio) {
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    const float h_px = std::max(1.0f, view_height_points * std::max(0.5f, dpi_scale));
    const float z = std::max(0.05f, zoom_ratio);
    return std::clamp(h_px / std::max(1e-4f, 2.0f * z * info.ppu), 0.05f, 5000.0f);
}

bool entity_rect_size_2d(Session& s, scene::LocalId id, float out_m[2], float out_px[2]) {
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr || !id.valid()) return false;
    const scene::Entity* e = doc->find(id);
    if (e == nullptr || !e->components.contains("Transform")) return false;
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    double base[2] = {1.0, 1.0};
    bool sliced = false;
    const bool has_sr = entity_local_base_size_2d(s, *e, base, sliced);
    if (has_sr && sliced) {
        out_m[0] = static_cast<float>(base[0]);
        out_m[1] = static_cast<float>(base[1]);
    } else {
        double sc[3] = {1.0, 1.0, 1.0};
        if (const auto tr = e->components.find("Transform"); tr != e->components.end()) (void)read_doubles(tr->second.find("scale"), 3, sc);
        out_m[0] = static_cast<float>(base[0] * std::fabs(sc[0]));
        out_m[1] = static_cast<float>(base[1] * std::fabs(sc[1]));
    }
    out_px[0] = out_m[0] * info.ppu;
    out_px[1] = out_m[1] * info.ppu;
    return true;
}

bool set_entity_rect_size_2d(Session& s, scene::LocalId id, int axis, float metres, std::string& error) {
    if (axis != 0 && axis != 1) { error = "axis must be 0 or 1"; return false; }
    return set_entity_rect_sizes_2d(s, id, axis == 0, metres, axis == 1, metres, error);
}

std::vector<Scene2DHandle> scene_2d_component_handles(Session& s, float view_width, float view_height) {
    std::vector<Scene2DHandle> out;
    if (!s.overlays || s.selection().size() != 1) return out;
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return out;
    const scene::LocalId id = s.selection().front();
    if (mark_of(s.edit_marks.hidden, *doc, id) != Mark::None || mark_of(s.edit_marks.locked, *doc, id) != Mark::None) return out;
    const scene::Entity* e = doc->find(id);
    if (e == nullptr) return out;

    if (s.view_overlays.lights_2d) {
        if (const auto li = e->components.find("Light2D"); li != e->components.end()) {
            const Light2DInfo info = read_light2d_info(*doc, id, li->second);
            const auto make_h = [&](GizmoHandle kind_h, double hx, double hy, double ax, double ay) {
                Scene2DHandle h;
                h.handle = kind_h;
                h.target = id;
                h.kind = info.kind;
                h.at[0] = static_cast<float>(hx); h.at[1] = static_cast<float>(hy); h.at[2] = static_cast<float>(info.oz);
                h.origin[0] = static_cast<float>(info.ox); h.origin[1] = static_cast<float>(info.oy); h.origin[2] = static_cast<float>(info.oz);
                h.axis[0] = static_cast<float>(ax); h.axis[1] = static_cast<float>(ay); h.axis[2] = 0.0f;
                for (int i = 0; i < 6; ++i) h.world_xy[i] = info.world_xy[i];
                h.values[0] = info.range; h.values[1] = info.cone; h.values[2] = info.ldx; h.values[3] = info.ldy;
                return h;
            };
            if (info.kind == 0) {
                out.push_back(make_h(GizmoHandle::Light2DRange, info.ox + info.range, info.oy, 1.0, 0.0));
            } else {
                const double dir_dist = info.range < 0.7 ? info.range * 0.5 : std::max(0.35, info.range * 0.55);
                out.push_back(make_h(GizmoHandle::Light2DRange, info.ox + info.wdx * info.range, info.oy + info.wdy * info.range, info.wdx, info.wdy));
                out.push_back(make_h(GizmoHandle::Light2DDirection, info.ox + info.wdx * dir_dist, info.oy + info.wdy * dir_dist, info.wdx, info.wdy));
                if (info.kind == 1) {
                    const double half = info.cone * kPiD / 360.0;
                    const double cs = std::cos(half), sn = std::sin(half);
                    const double px = info.wdx * cs - info.wdy * sn, py = info.wdx * sn + info.wdy * cs;
                    const double nx = info.wdx * cs + info.wdy * sn, ny = -info.wdx * sn + info.wdy * cs;
                    out.push_back(make_h(GizmoHandle::Light2DConePos, info.ox + px * info.range, info.oy + py * info.range, info.wdx, info.wdy));
                    out.push_back(make_h(GizmoHandle::Light2DConeNeg, info.ox + nx * info.range, info.oy + ny * info.range, info.wdx, info.wdy));
                }
            }
        }
    }

    if (s.view_overlays.occluders_2d) {
        if (const auto oi = e->components.find("Occluder2D"); oi != e->components.end()) {
            double pa[2] = {-0.5, 0.0}, pb[2] = {0.5, 0.0};
            (void)read_doubles(oi->second.find("a"), 2, pa);
            (void)read_doubles(oi->second.find("b"), 2, pb);
            const Aff2D wm = world_aff(*doc, id);
            const auto emit_end = [&](GizmoHandle kind_h, const double pt[2]) {
                Scene2DHandle h;
                h.handle = kind_h;
                h.target = id;
                h.at[0] = static_cast<float>(wm.m[0] * pt[0] + wm.m[3] * pt[1] + wm.m[9]);
                h.at[1] = static_cast<float>(wm.m[1] * pt[0] + wm.m[4] * pt[1] + wm.m[10]);
                h.at[2] = static_cast<float>(wm.m[11]);
                h.origin[0] = static_cast<float>(wm.m[9]); h.origin[1] = static_cast<float>(wm.m[10]); h.origin[2] = static_cast<float>(wm.m[11]);
                h.world_xy[0] = wm.m[0]; h.world_xy[1] = wm.m[1];
                h.world_xy[2] = wm.m[3]; h.world_xy[3] = wm.m[4];
                h.world_xy[4] = wm.m[9]; h.world_xy[5] = wm.m[10];
                h.values[0] = pa[0]; h.values[1] = pa[1]; h.values[2] = pb[0]; h.values[3] = pb[1];
                out.push_back(h);
            };
            emit_end(GizmoHandle::Occluder2DA, pa);
            emit_end(GizmoHandle::Occluder2DB, pb);
        }
    }

    if (s.view_overlays.camera_2d) {
        if (const auto ci = e->components.find("Camera2D"); ci != e->components.end()) {
            const Camera2DGeom g = read_camera2d_geom(*doc, id, ci->second);
            const Camera ec = effective_scene_camera(s, view_width, view_height);
            const double min_sep = ec.orthographic ? 16.0 * (2.0 * static_cast<double>(ec.ortho_size) / std::max(1.0, static_cast<double>(view_height))) : 0.35;
            const auto emit_cam = [&](GizmoHandle kind_h, double hx, double hy, double ax, double ay) {
                Scene2DHandle h;
                h.handle = kind_h;
                h.target = id;
                h.at[0] = static_cast<float>(hx); h.at[1] = static_cast<float>(hy); h.at[2] = static_cast<float>(g.cz);
                h.origin[0] = static_cast<float>(g.cx); h.origin[1] = static_cast<float>(g.cy); h.origin[2] = static_cast<float>(g.cz);
                h.axis[0] = static_cast<float>(ax); h.axis[1] = static_cast<float>(ay); h.axis[2] = 0.0f;
                if (kind_h == GizmoHandle::Camera2DOffset) {
                    h.values[0] = g.offset[0]; h.values[1] = g.offset[1]; h.values[2] = g.off_base[0]; h.values[3] = g.off_base[1];
                } else if (kind_h >= GizmoHandle::Camera2DMarginLeft && kind_h <= GizmoHandle::Camera2DMarginTop) {
                    for (int i = 0; i < 4; ++i) h.values[i] = g.margins[i];
                } else {
                    h.values[0] = g.ref_w; h.values[1] = g.ref_h; h.values[2] = g.ppu; h.values[3] = 0.0;
                    h.extra[0] = g.hw; h.extra[1] = g.hh;
                }
                out.push_back(h);
            };
            emit_cam(GizmoHandle::Camera2DFrameLeft, g.cx - g.hw, g.cy, -1.0, 0.0);
            emit_cam(GizmoHandle::Camera2DFrameRight, g.cx + g.hw, g.cy, 1.0, 0.0);
            emit_cam(GizmoHandle::Camera2DFrameBottom, g.cx, g.cy - g.hh, 0.0, -1.0);
            emit_cam(GizmoHandle::Camera2DFrameTop, g.cx, g.cy + g.hh, 0.0, 1.0);
            emit_cam(GizmoHandle::Camera2DOffset, g.off_base[0] + g.offset[0], g.off_base[1] + g.offset[1], 1.0, 0.0);
            emit_cam(GizmoHandle::Camera2DMarginLeft, g.cx - std::max(g.margins[0], min_sep), g.cy, -1.0, 0.0);
            emit_cam(GizmoHandle::Camera2DMarginRight, g.cx + std::max(g.margins[1], min_sep), g.cy, 1.0, 0.0);
            emit_cam(GizmoHandle::Camera2DMarginBottom, g.cx, g.cy - std::max(g.margins[2], min_sep), 0.0, -1.0);
            emit_cam(GizmoHandle::Camera2DMarginTop, g.cx, g.cy + std::max(g.margins[3], min_sep), 0.0, 1.0);
        }
    }
    return out;
}

bool selected_has_2d_component_handles(Session& s) {
    if (!s.overlays || s.selection().size() != 1) return false;
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return false;
    const scene::LocalId id = s.selection().front();
    if (mark_of(s.edit_marks.hidden, *doc, id) != Mark::None || mark_of(s.edit_marks.locked, *doc, id) != Mark::None) return false;
    const scene::Entity* e = doc->find(id);
    if (e == nullptr) return false;
    return (s.view_overlays.lights_2d && e->components.contains("Light2D")) ||
           (s.view_overlays.occluders_2d && e->components.contains("Occluder2D")) ||
           (s.view_overlays.camera_2d && e->components.contains("Camera2D"));
}

bool selection_has_2d_visual_bounds(Session& s) {
    const scene::Document* doc = shown_doc(s);
    if (doc == nullptr) return false;
    for (const scene::LocalId id : s.selection()) {
        const scene::Entity* e = doc->find(id);
        if (e == nullptr) continue;
        if (e->components.contains("SpriteRenderer") || e->components.contains("MeshRenderer") || e->components.contains("Text3D") || e->components.contains("CsgBrush") || e->components.contains("TileLayer2D"))
            return true;
    }
    float lo[3], hi[3];
    return scene_view(s).selection_bounds(lo, hi);
}

void paint_scene_2d_overlay(Session& s, ui::DrawList& out, const ui::Rect& view) {
    if (!s.overlays || !s.camera.mode_2d || view.width <= 1.0f || view.height <= 1.0f) return;
    const Camera ec = effective_scene_camera(s, view.width, view.height);
    const Scene2DCameraInfo cam = scene_2d_camera_info(s);
    const float world_per_pt = (2.0f * ec.ortho_size) / view.height;
    const float half_w = world_per_pt * view.width * 0.5f;
    const float half_h = ec.ortho_size;
    const float x_lo = ec.x - half_w, x_hi = ec.x + half_w;
    const float y_lo = ec.y - half_h, y_hi = ec.y + half_h;
    const auto to_sx = [&](float wx) { return view.x + view.width * 0.5f + (wx - ec.x) / world_per_pt; };
    const auto to_sy = [&](float wy) { return view.y + view.height * 0.5f - (wy - ec.y) / world_per_pt; };

    const auto grid_lines = [](float lo, float hi, auto draw) {
        const std::int64_t first = core::saturate_cast<int>(std::floor(lo));
        const std::int64_t last = core::saturate_cast<int>(std::ceil(hi));
        if (last <= first || last - first > 512) return;
        for (auto line = first; line <= last; ++line) draw(static_cast<int>(line));
    };

    // 1. Pixel grid when an artwork pixel is at least 8 screen points wide.
    const float pts_per_px = 1.0f / std::max(1e-6f, world_per_pt * cam.ppu);
    if (pts_per_px >= 8.0f) {
        const float alpha = std::clamp((pts_per_px - 8.0f) / 16.0f, 0.0f, 1.0f) * 0.10f + 0.06f;
        const ui::Color minor = ui::Color::rgba(1.0f, 1.0f, 1.0f, alpha);
        const ui::Color major = ui::Color::rgba(1.0f, 1.0f, 1.0f, std::min(0.32f, alpha * 2.2f));
        const int ppu_i = std::max(1, core::saturate_cast<int>(std::round(cam.ppu)));
        grid_lines(x_lo * cam.ppu, x_hi * cam.ppu, [&](int ix) {
            const float sx = to_sx(static_cast<float>(ix) / cam.ppu);
            out.line(sx, view.y, sx, view.y + view.height, 1.0f, (ix % ppu_i == 0) ? major : minor);
        });
        grid_lines(y_lo * cam.ppu, y_hi * cam.ppu, [&](int iy) {
            const float sy = to_sy(static_cast<float>(iy) / cam.ppu);
            out.line(view.x, sy, view.x + view.width, sy, 1.0f, (iy % ppu_i == 0) ? major : minor);
        });
    }

    // 2. Cell grid of the chosen TileLayer2D.
    float tile_origin[2] = {0.0f, 0.0f};
    float cell_size = 1.0f;
    if (active_tile_layer_grid(s, tile_origin, cell_size, true)) {
        const float pts_per_cell = cell_size / std::max(1e-6f, world_per_pt);
        if (pts_per_cell >= 6.0f) {
            const ui::Color cell_col = ui::Color::rgba(0.35f, 0.78f, 0.98f, 0.28f);
            const ui::Color chunk_col = ui::Color::rgba(0.35f, 0.78f, 0.98f, 0.55f);
            grid_lines((x_lo - tile_origin[0]) / cell_size, (x_hi - tile_origin[0]) / cell_size, [&](int cx) {
                const float sx = to_sx(tile_origin[0] + static_cast<float>(cx) * cell_size);
                out.line(sx, view.y, sx, view.y + view.height, (cx % 16 == 0) ? 1.5f : 1.0f, (cx % 16 == 0) ? chunk_col : cell_col);
            });
            grid_lines((y_lo - tile_origin[1]) / cell_size, (y_hi - tile_origin[1]) / cell_size, [&](int cy) {
                const float sy = to_sy(tile_origin[1] + static_cast<float>(cy) * cell_size);
                out.line(view.x, sy, view.x + view.width, sy, (cy % 16 == 0) ? 1.5f : 1.0f, (cy % 16 == 0) ? chunk_col : cell_col);
            });
        }
    }

    // 3. Game Pixels camera frame outline when active.
    if (game_pixels_active(s) && cam.has_camera) {
        const float fw = static_cast<float>(cam.ref_w) / cam.ppu;
        const float fh = static_cast<float>(cam.ref_h) / cam.ppu;
        const float cx = cam.pixel_snap ? std::round(cam.pos[0] * cam.ppu) / cam.ppu : cam.pos[0];
        const float cy = cam.pixel_snap ? std::round(cam.pos[1] * cam.ppu) / cam.ppu : cam.pos[1];
        const float sx0 = to_sx(cx - fw * 0.5f), sx1 = to_sx(cx + fw * 0.5f);
        const float sy0 = to_sy(cy + fh * 0.5f), sy1 = to_sy(cy - fh * 0.5f);
        const float widths[4] = {1.5f, 1.5f, 1.5f, 1.5f};
        const ui::Rect frame{sx0 - 1.5f, sy0 - 1.5f, (sx1 - sx0) + 3.0f, (sy1 - sy0) + 3.0f};
        out.border(frame, ui::Color::rgba(0.98f, 0.78f, 0.25f, 0.90f), widths);
        draw_pill(out, view, sx0, sy0 - 20.0f, "Game Pixels " + std::to_string(cam.ref_w) + "x" + std::to_string(cam.ref_h),
                  ui::Color::rgba(0.10f, 0.12f, 0.16f, 0.88f), ui::Color::rgba(0.98f, 0.86f, 0.45f, 1.0f));
    }

    // 4. Active neighbour snap guide lines with label naming what was met.
    const std::vector<SnapGuide2D>& guides = scene_2d_snap_guides(s);
    const ui::Color guide_col = ui::Color::rgba(1.0f, 0.35f, 0.65f, 0.95f);
    for (const SnapGuide2D& g : guides) {
        if (g.axis == 0) {
            const float sx = to_sx(g.at);
            const float sy0 = to_sy(g.hi), sy1 = to_sy(g.lo);
            out.line(sx, std::min(sy0, sy1) - 12.0f, sx, std::max(sy0, sy1) + 12.0f, 1.5f, guide_col);
            draw_pill(out, view, sx + 6.0f, std::min(sy0, sy1) - 22.0f, g.label,
                      ui::Color::rgba(0.18f, 0.06f, 0.12f, 0.92f), ui::Color::rgba(1.0f, 0.88f, 0.94f, 1.0f));
        } else {
            const float sy = to_sy(g.at);
            const float sx0 = to_sx(g.lo), sx1 = to_sx(g.hi);
            out.line(std::min(sx0, sx1) - 12.0f, sy, std::max(sx0, sx1) + 12.0f, sy, 1.5f, guide_col);
            draw_pill(out, view, std::min(sx0, sx1), sy - 22.0f, g.label,
                      ui::Color::rgba(0.18f, 0.06f, 0.12f, 0.92f), ui::Color::rgba(1.0f, 0.88f, 0.94f, 1.0f));
        }
    }

    // 5. Rect tool size readout in pixels beside metres (only for entities with visual bounds).
    if (s.tool == "rect" && !s.selection().empty() && (selection_has_2d_visual_bounds(s) || !selected_has_2d_component_handles(s))) {
        const GizmoFrame gf = gizmo_frame(s, view.width, view.height);
        if (gf.valid && gf.tool) {
            const float wm = std::fabs(gf.rect[2] - gf.rect[0]);
            const float hm = std::fabs(gf.rect[3] - gf.rect[1]);
            const float wpx = wm * cam.ppu;
            const float hpx = hm * cam.ppu;
            const float bx = to_sx(gf.centre[0] + gf.rect[0]);
            const float by = to_sy(gf.centre[1] + gf.rect[1]) + 6.0f;
            const std::string tag = format_trim(static_cast<double>(wpx)) + " x " + format_trim(static_cast<double>(hpx)) + " px  (" + format_trim(static_cast<double>(wm)) + " x " + format_trim(static_cast<double>(hm)) + " m)";
            draw_pill(out, view, bx, by, tag, ui::Color::rgba(0.08f, 0.10f, 0.14f, 0.86f), ui::Color::rgba(0.92f, 0.95f, 1.0f, 1.0f));
        }
    }
}

void reset_scene_2d_overlay_scan_count(Session& s) noexcept {
    if (const OverlayEntityCache* c = find_overlay_entity_cache(s)) const_cast<OverlayEntityCache*>(c)->last_scanned = 0;
}

void record_scene_2d_overlays(GizmoRecorder& r) {
    Session& s = r.s;
    const scene::Document& doc = r.doc;
    if (!s.overlays) return;
    if (!s.view_overlays.colliders_2d && !s.view_overlays.lights_2d && !s.view_overlays.occluders_2d && !s.view_overlays.camera_2d) return;

    OverlayEntityCache& cache = overlay_entity_cache(s);
    const std::uint64_t cur_rev = s.playing() ? s.version() : (s.active() != nullptr ? s.active()->revision : 0);
    if (cache.doc == &doc && cache.doc_rev == cur_rev && cache.playing == s.playing() && cache.mode_2d == s.camera.mode_2d) {
        cache.last_scanned = 0;
    } else {
        cache.doc = &doc;
        cache.doc_rev = cur_rev;
        cache.playing = s.playing();
        cache.mode_2d = s.camera.mode_2d;
        cache.colliders.clear();
        cache.lights.clear();
        cache.occluders.clear();
        cache.cameras.clear();
        const std::vector<scene::LocalId> all_ids = doc.all();
        cache.last_scanned = all_ids.size();
        for (const scene::LocalId id : all_ids) {
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const bool has_col = e->components.contains("Collider") || e->components.contains("CharacterMotor");
            if (has_col && (s.camera.mode_2d || has_body_2d_context(doc, *e))) cache.colliders.push_back(id);
            if (e->components.contains("Light2D")) cache.lights.push_back(id);
            if (e->components.contains("Occluder2D")) cache.occluders.push_back(id);
            if (e->components.contains("Camera2D")) cache.cameras.push_back(id);
        }
    }

    const auto emit_loop = [&](const std::vector<schema::Vec3>& pts, float lw, const ui::Color& col, bool closed) {
        if (pts.size() < 2) return;
        for (std::size_t i = 0; i + 1 < pts.size(); ++i) r.add(GizmoKind::Line, pts[i], pts[i + 1], {}, lw, col);
        if (closed && pts.size() >= 3) r.add(GizmoKind::Line, pts.back(), pts.front(), {}, lw, col);
    };

    // 1. XY collider outlines (Collider Box/Sphere/Capsule/Cylinder and CharacterMotor).
    if (s.view_overlays.colliders_2d && !cache.colliders.empty()) {
        for (const scene::LocalId id : cache.colliders) {
            if (mark_of(s.edit_marks.hidden, doc, id) != Mark::None) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const bool sel = r.selection.contains(id.value);
            const Aff2D wm = world_aff(doc, id);
            if (const auto ci = e->components.find("Collider"); ci != e->components.end()) {
                r.begin(id, "Collider");
                const Value& c = ci->second;
                std::string shape = "Box";
                if (const Value* sv = c.find("shape"); sv != nullptr && sv->type() == Type::String) shape = sv->as_string();
                double sz[3] = {1.0, 1.0, 1.0}, ctr[3] = {0.0, 0.0, 0.0}, rot[4] = {0.0, 0.0, 0.0, 1.0};
                (void)read_doubles(c.find("size"), 3, sz);
                (void)read_doubles(c.find("center"), 3, ctr);
                (void)read_doubles(c.find("rotation"), 4, rot);
                const bool trigger = read_bool(c, "trigger", false);
                const bool one_way = !trigger && has_one_way_body_2d(doc, *e);
                const float alpha = sel ? 0.92f : 0.62f;
                const ui::Color col = trigger ? ui::Color::rgba(0.32f, 0.78f, 0.98f, alpha) : ui::Color::rgba(0.30f, 0.90f, 0.48f, alpha);
                const float lw = sel ? 1.8f : 1.3f;
                const double qlen = std::sqrt(rot[0] * rot[0] + rot[1] * rot[1] + rot[2] * rot[2] + rot[3] * rot[3]);
                const double qx = qlen > 1e-12 ? rot[0] / qlen : 0.0, qy = qlen > 1e-12 ? rot[1] / qlen : 0.0;
                const double qz = qlen > 1e-12 ? rot[2] / qlen : 0.0, qw = qlen > 1e-12 ? rot[3] / qlen : 1.0;
                Aff2D loc;
                loc.m[0] = 1.0 - 2.0 * (qy * qy + qz * qz); loc.m[1] = 2.0 * (qx * qy + qz * qw);
                loc.m[3] = 2.0 * (qx * qy - qz * qw);       loc.m[4] = 1.0 - 2.0 * (qx * qx + qz * qz);
                loc.m[9] = ctr[0]; loc.m[10] = ctr[1]; loc.m[11] = ctr[2];
                const Aff2D cm = mul_aff(wm, loc);
                const auto pt_of = [&](double lx, double ly) -> schema::Vec3 {
                    return {static_cast<float>(cm.m[0] * lx + cm.m[3] * ly + cm.m[9]),
                            static_cast<float>(cm.m[1] * lx + cm.m[4] * ly + cm.m[10]),
                            static_cast<float>(cm.m[11])};
                };
                std::vector<schema::Vec3> pts;
                if (shape == "Sphere") {
                    const double rad = std::max(0.005, sz[0] * 0.5);
                    pts.reserve(32);
                    for (int k = 0; k < 32; ++k) {
                        const double a = 2.0 * kPiD * static_cast<double>(k) / 32.0;
                        pts.push_back(pt_of(std::cos(a) * rad, std::sin(a) * rad));
                    }
                    emit_loop(pts, lw, col, true);
                } else if (shape == "Capsule") {
                    const double rad = std::max(0.005, sz[0] * 0.5);
                    const double half_seg = std::max(0.0, sz[1] * 0.5 - rad);
                    pts.reserve(34);
                    for (int k = 0; k <= 16; ++k) {
                        const double a = kPiD * static_cast<double>(k) / 16.0;
                        pts.push_back(pt_of(std::cos(a) * rad, half_seg + std::sin(a) * rad));
                    }
                    for (int k = 0; k <= 16; ++k) {
                        const double a = kPiD + kPiD * static_cast<double>(k) / 16.0;
                        pts.push_back(pt_of(std::cos(a) * rad, -half_seg + std::sin(a) * rad));
                    }
                    emit_loop(pts, lw, col, true);
                } else if (shape == "Box" || shape == "Cylinder") {
                    const double hx = std::max(0.005, sz[0] * 0.5), hy = std::max(0.005, sz[1] * 0.5);
                    pts = {pt_of(-hx, -hy), pt_of(hx, -hy), pt_of(hx, hy), pt_of(-hx, hy)};
                    emit_loop(pts, lw, col, true);
                    if (one_way) {
                        const ui::Color accent = ui::Color::rgba(0.65f, 1.0f, 0.45f, 0.96f);
                        r.add(GizmoKind::Line, pts[3], pts[2], {}, lw + 1.4f, accent);
                        const double chev = std::clamp(std::min(hx, hy) * 0.35, 0.08, 0.30);
                        const schema::Vec3 tip = pt_of(0.0, hy + chev);
                        r.add(GizmoKind::Line, pt_of(-chev * 0.8, hy + chev * 0.25), tip, {}, 1.5f, accent);
                        r.add(GizmoKind::Line, pt_of(chev * 0.8, hy + chev * 0.25), tip, {}, 1.5f, accent);
                    }
                }
            }
            if (const auto mi = e->components.find("CharacterMotor"); mi != e->components.end()) {
                r.begin(id, "CharacterMotor");
                const double rad = std::max(0.01, read_num(mi->second, "radius", 0.35));
                const double h = std::max(2.0 * rad, read_num(mi->second, "height", 1.8));
                const double cy_lo = rad, cy_hi = h - rad;
                const ui::Color col = ui::Color::rgba(0.25f, 0.92f, 0.72f, sel ? 0.92f : 0.62f);
                const float lw = sel ? 1.8f : 1.3f;
                const auto pt_m = [&](double lx, double ly) -> schema::Vec3 {
                    return {static_cast<float>(wm.m[0] * lx + wm.m[3] * ly + wm.m[9]),
                            static_cast<float>(wm.m[1] * lx + wm.m[4] * ly + wm.m[10]),
                            static_cast<float>(wm.m[11])};
                };
                std::vector<schema::Vec3> pts;
                pts.reserve(34);
                for (int k = 0; k <= 16; ++k) {
                    const double a = kPiD * static_cast<double>(k) / 16.0;
                    pts.push_back(pt_m(std::cos(a) * rad, cy_hi + std::sin(a) * rad));
                }
                for (int k = 0; k <= 16; ++k) {
                    const double a = kPiD + kPiD * static_cast<double>(k) / 16.0;
                    pts.push_back(pt_m(std::cos(a) * rad, cy_lo + std::sin(a) * rad));
                }
                emit_loop(pts, lw, col, true);
            }
        }
    }

    // 2. 2D light overlays (Point range ring, Spot cone/arc/direction, Directional shadow reach rays).
    if (s.view_overlays.lights_2d && !cache.lights.empty()) {
        for (const scene::LocalId id : cache.lights) {
            if (mark_of(s.edit_marks.hidden, doc, id) != Mark::None) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const auto li = e->components.find("Light2D");
            if (li == e->components.end()) continue;
            r.begin(id, "Light2D");
            const bool sel = r.selection.contains(id.value);
            const Light2DInfo info = read_light2d_info(doc, id, li->second);
            ui::Color wire = info.color;
            wire.a = sel ? 0.92f : 0.45f;
            ui::Color soft = info.color;
            soft.a = sel ? 0.48f : 0.24f;
            const float lw = sel ? 1.8f : 1.2f;
            const schema::Vec3 orig{static_cast<float>(info.ox), static_cast<float>(info.oy), static_cast<float>(info.oz)};
            if (info.kind == 0) {
                std::vector<schema::Vec3> ring;
                ring.reserve(48);
                for (int k = 0; k < 48; ++k) {
                    const double a = 2.0 * kPiD * static_cast<double>(k) / 48.0;
                    ring.push_back({static_cast<float>(info.ox + std::cos(a) * info.range),
                                    static_cast<float>(info.oy + std::sin(a) * info.range),
                                    static_cast<float>(info.oz)});
                }
                emit_loop(ring, lw, wire, true);
            } else if (info.kind == 1) {
                const double base_ang = std::atan2(info.wdy, info.wdx);
                const double half = info.cone * kPiD / 360.0;
                std::vector<schema::Vec3> arc;
                arc.reserve(25);
                for (int k = 0; k <= 24; ++k) {
                    const double a = base_ang - half + (2.0 * half) * static_cast<double>(k) / 24.0;
                    arc.push_back({static_cast<float>(info.ox + std::cos(a) * info.range),
                                   static_cast<float>(info.oy + std::sin(a) * info.range),
                                   static_cast<float>(info.oz)});
                }
                r.add(GizmoKind::Line, orig, arc.front(), {}, lw, wire);
                r.add(GizmoKind::Line, orig, arc.back(), {}, lw, wire);
                emit_loop(arc, lw, wire, false);
                const double dash_step = std::max(0.25, info.range / 12.0);
                for (const double sign : {-1.0, 1.0}) {
                    const double ia = base_ang + sign * half * 0.8;
                    const schema::Vec3 tip{static_cast<float>(info.ox + std::cos(ia) * info.range),
                                           static_cast<float>(info.oy + std::sin(ia) * info.range),
                                           static_cast<float>(info.oz)};
                    add_dashed_line(r, orig, tip, 1.1f, soft, dash_step);
                }
                const schema::Vec3 dir_tip{static_cast<float>(info.ox + info.wdx * info.range),
                                           static_cast<float>(info.oy + info.wdy * info.range),
                                           static_cast<float>(info.oz)};
                add_dashed_line(r, orig, dir_tip, 1.2f, soft, dash_step);
            } else {
                const double px = -info.wdy, py = info.wdx;
                const double bar = std::clamp(info.range * 0.25, 0.4, 2.0);
                const schema::Vec3 b0{static_cast<float>(info.ox - px * bar), static_cast<float>(info.oy - py * bar), static_cast<float>(info.oz)};
                const schema::Vec3 b1{static_cast<float>(info.ox + px * bar), static_cast<float>(info.oy + py * bar), static_cast<float>(info.oz)};
                r.add(GizmoKind::Line, b0, b1, {}, lw, wire);
                for (const double off : {-bar * 0.75, 0.0, bar * 0.75}) {
                    const schema::Vec3 s0{static_cast<float>(info.ox + px * off), static_cast<float>(info.oy + py * off), static_cast<float>(info.oz)};
                    const schema::Vec3 s1{static_cast<float>(info.ox + px * off + info.wdx * info.range),
                                          static_cast<float>(info.oy + py * off + info.wdy * info.range),
                                          static_cast<float>(info.oz)};
                    r.add(GizmoKind::Line, s0, s1, {}, off == 0.0 ? lw : 1.2f, off == 0.0 ? wire : soft);
                }
            }
            r.add(GizmoKind::Marker, orig, {6.0f, 6.0f, 1.0f}, {}, 6.0f, wire);
        }
    }

    // 3. 2D shadow outlines (Occluder2D segments with side ticks).
    if (s.view_overlays.occluders_2d && !cache.occluders.empty()) {
        for (const scene::LocalId id : cache.occluders) {
            if (mark_of(s.edit_marks.hidden, doc, id) != Mark::None) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const auto oi = e->components.find("Occluder2D");
            if (oi == e->components.end()) continue;
            r.begin(id, "Occluder2D");
            const bool sel = r.selection.contains(id.value);
            double pa[2] = {-0.5, 0.0}, pb[2] = {0.5, 0.0};
            (void)read_doubles(oi->second.find("a"), 2, pa);
            (void)read_doubles(oi->second.find("b"), 2, pb);
            const Aff2D wm = world_aff(doc, id);
            const double ax = wm.m[0] * pa[0] + wm.m[3] * pa[1] + wm.m[9];
            const double ay = wm.m[1] * pa[0] + wm.m[4] * pa[1] + wm.m[10];
            const double bx = wm.m[0] * pb[0] + wm.m[3] * pb[1] + wm.m[9];
            const double by = wm.m[1] * pb[0] + wm.m[4] * pb[1] + wm.m[10];
            const float wz = static_cast<float>(wm.m[11]);
            const schema::Vec3 va{static_cast<float>(ax), static_cast<float>(ay), wz};
            const schema::Vec3 vb{static_cast<float>(bx), static_cast<float>(by), wz};
            const ui::Color col = ui::Color::rgba(0.98f, 0.54f, 0.22f, sel ? 0.96f : 0.65f);
            r.add(GizmoKind::Line, va, vb, {}, sel ? 2.4f : 1.6f, col);
            const double dx = bx - ax, dy = by - ay;
            const double wlen = std::hypot(dx, dy);
            if (wlen > 1e-4) {
                const double tick = std::clamp(wlen * 0.12, 0.08, 0.35);
                const double nx = (-dy / wlen) * tick, ny = (dx / wlen) * tick;
                const double mx = (ax + bx) * 0.5, my = (ay + by) * 0.5;
                r.add(GizmoKind::Line, {static_cast<float>(mx - nx), static_cast<float>(my - ny), wz},
                      {static_cast<float>(mx + nx), static_cast<float>(my + ny), wz}, {}, 1.4f, col);
            }
            if (!sel) {
                r.add(GizmoKind::Marker, va, {5.0f, 5.0f, 1.0f}, {}, 5.0f, col);
                r.add(GizmoKind::Marker, vb, {5.0f, 5.0f, 1.0f}, {}, 5.0f, col);
            }
        }
    }

    // 4. 2D camera overlays (frame, dead-zone margins and follow offset).
    if (s.view_overlays.camera_2d && !cache.cameras.empty()) {
        for (const scene::LocalId id : cache.cameras) {
            if (mark_of(s.edit_marks.hidden, doc, id) != Mark::None) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const auto ci = e->components.find("Camera2D");
            if (ci == e->components.end()) continue;
            r.begin(id, "Camera2D");
            const bool sel = r.selection.contains(id.value);
            const Camera2DGeom g = read_camera2d_geom(doc, id, ci->second);
            const float wz = static_cast<float>(g.cz);
            const ui::Color frame_col = ui::Color::rgba(0.96f, 0.82f, 0.34f, sel ? 0.94f : 0.48f);
            const float lw = sel ? 1.8f : 1.2f;
            const schema::Vec3 fl_t{static_cast<float>(g.cx - g.hw), static_cast<float>(g.cy + g.hh), wz};
            const schema::Vec3 fr_t{static_cast<float>(g.cx + g.hw), static_cast<float>(g.cy + g.hh), wz};
            const schema::Vec3 fr_b{static_cast<float>(g.cx + g.hw), static_cast<float>(g.cy - g.hh), wz};
            const schema::Vec3 fl_b{static_cast<float>(g.cx - g.hw), static_cast<float>(g.cy - g.hh), wz};
            emit_loop({fl_t, fr_t, fr_b, fl_b}, lw, frame_col, true);
            if (sel) {
                const std::string tag = std::to_string(core::saturate_cast<int>(std::round(g.ref_w))) + "x" +
                                        std::to_string(core::saturate_cast<int>(std::round(g.ref_h))) + " (" + format_trim(g.ppu) + " PPU)";
                auto& bytes = r.batch.text;
                const std::uint32_t first = static_cast<std::uint32_t>(bytes.size());
                bytes.insert(bytes.end(), tag.begin(), tag.end());
                r.add(GizmoKind::Label, fl_t, {}, {}, 1.0f, ui::Color::rgba(0.98f, 0.86f, 0.45f, 1.0f), first, static_cast<std::uint32_t>(tag.size()));
            }
            const double dash_step = std::max(0.15, (g.hw + g.hh) * 0.04);
            const bool has_margins = g.margins[0] > 1e-4 || g.margins[1] > 1e-4 || g.margins[2] > 1e-4 || g.margins[3] > 1e-4;
            if (sel || has_margins) {
                const ui::Color mcol = ui::Color::rgba(0.35f, 0.85f, 0.96f, sel ? 0.86f : 0.45f);
                const schema::Vec3 ml_t{static_cast<float>(g.cx - g.margins[0]), static_cast<float>(g.cy + g.margins[3]), wz};
                const schema::Vec3 mr_t{static_cast<float>(g.cx + g.margins[1]), static_cast<float>(g.cy + g.margins[3]), wz};
                const schema::Vec3 mr_b{static_cast<float>(g.cx + g.margins[1]), static_cast<float>(g.cy - g.margins[2]), wz};
                const schema::Vec3 ml_b{static_cast<float>(g.cx - g.margins[0]), static_cast<float>(g.cy - g.margins[2]), wz};
                add_dashed_line(r, ml_t, mr_t, 1.3f, mcol, dash_step);
                add_dashed_line(r, mr_t, mr_b, 1.3f, mcol, dash_step);
                add_dashed_line(r, mr_b, ml_b, 1.3f, mcol, dash_step);
                add_dashed_line(r, ml_b, ml_t, 1.3f, mcol, dash_step);
            }
            const bool has_offset = std::fabs(g.offset[0]) > 1e-4 || std::fabs(g.offset[1]) > 1e-4;
            if (sel || has_offset || g.has_target) {
                const ui::Color ocol = ui::Color::rgba(0.95f, 0.55f, 0.92f, sel ? 0.92f : 0.50f);
                const schema::Vec3 base{static_cast<float>(g.off_base[0]), static_cast<float>(g.off_base[1]), wz};
                const schema::Vec3 tgt{static_cast<float>(g.off_base[0] + g.offset[0]), static_cast<float>(g.off_base[1] + g.offset[1]), wz};
                add_dashed_line(r, base, tgt, 1.3f, ocol, dash_step);
                r.add(GizmoKind::Diamond, tgt, {5.0f, 5.0f, 1.0f}, {}, 5.0f, ocol);
            }
        }
    }
}

void record_tile_preview(GizmoRecorder& r) {
    Session& s = r.s;
    if (!s.overlays || s.playing()) return;
    const TilePalette* tp = find_tile_palette(s);
    if (tp == nullptr || !tp->active()) return;
    float org[2] = {0.0f, 0.0f};
    float cs = 1.0f, depth = 0.0f;
    (void)tp->layer_grid(org, cs, depth);
    const double dcs = static_cast<double>(cs);
    const float wz = depth;
    r.begin(scene::LocalId{}, "TilePreview");
    if (tp->has_selection) {
        const float wx0 = static_cast<float>(static_cast<double>(org[0]) + static_cast<double>(tp->sel_x0) * dcs);
        const float wy0 = static_cast<float>(static_cast<double>(org[1]) + static_cast<double>(tp->sel_y0) * dcs);
        const float wx1 = static_cast<float>(static_cast<double>(org[0]) + static_cast<double>(tp->sel_x1 + 1) * dcs);
        const float wy1 = static_cast<float>(static_cast<double>(org[1]) + static_cast<double>(tp->sel_y1 + 1) * dcs);
        const ui::Color scol = ui::Color::rgba(0.98f, 0.84f, 0.28f, 0.95f);
        const double step = std::max(0.15, dcs * 0.35);
        add_dashed_line(r, {wx0, wy1, wz}, {wx1, wy1, wz}, 1.8f, scol, step);
        add_dashed_line(r, {wx1, wy1, wz}, {wx1, wy0, wz}, 1.8f, scol, step);
        add_dashed_line(r, {wx1, wy0, wz}, {wx0, wy0, wz}, 1.8f, scol, step);
        add_dashed_line(r, {wx0, wy0, wz}, {wx0, wy1, wz}, 1.8f, scol, step);
    }
    std::vector<TilePalette::PreviewCell> cells;
    tp->collect_preview(cells);
    const std::size_t max_draw = std::min<std::size_t>(cells.size(), 2048);
    for (std::size_t i = 0; i < max_draw; ++i) {
        const TilePalette::PreviewCell& pc = cells[i];
        const double x0 = static_cast<double>(org[0]) + static_cast<double>(pc.x) * dcs;
        const double y0 = static_cast<double>(org[1]) + static_cast<double>(pc.y) * dcs;
        const double x1 = x0 + dcs;
        const double y1 = y0 + dcs;
        const schema::Vec3 bl{static_cast<float>(x0), static_cast<float>(y0), wz};
        const schema::Vec3 br{static_cast<float>(x1), static_cast<float>(y0), wz};
        const schema::Vec3 tr{static_cast<float>(x1), static_cast<float>(y1), wz};
        const schema::Vec3 tl{static_cast<float>(x0), static_cast<float>(y1), wz};
        const ui::Color fill = pc.erase ? ui::Color::rgba(0.95f, 0.30f, 0.25f, 0.26f) : ui::Color::rgba(0.28f, 0.78f, 1.0f, 0.24f);
        const ui::Color edge = pc.erase ? ui::Color::rgba(0.98f, 0.38f, 0.32f, 0.94f) : ui::Color::rgba(0.35f, 0.85f, 1.0f, 0.95f);
        r.add(GizmoKind::Triangle, bl, br, tr, 1.0f, fill);
        r.add(GizmoKind::Triangle, bl, tr, tl, 1.0f, fill);
        r.add(GizmoKind::Line, bl, br, {}, 1.5f, edge);
        r.add(GizmoKind::Line, br, tr, {}, 1.5f, edge);
        r.add(GizmoKind::Line, tr, tl, {}, 1.5f, edge);
        r.add(GizmoKind::Line, tl, bl, {}, 1.5f, edge);
        if (!pc.erase) {
            const std::uint8_t turn = physics::tile_cell_turn(pc.packed);
            const auto tip = physics::tile_turn_point(turn, 0.0f, 0.32f);
            const auto tail = physics::tile_turn_point(turn, 0.0f, -0.22f);
            const auto barb = physics::tile_turn_point(turn, 0.18f, 0.12f);
            const double cx = (x0 + x1) * 0.5, cy = (y0 + y1) * 0.5;
            const schema::Vec3 p_tail{static_cast<float>(cx + static_cast<double>(tail.x) * dcs), static_cast<float>(cy + static_cast<double>(tail.y) * dcs), wz};
            const schema::Vec3 p_tip{static_cast<float>(cx + static_cast<double>(tip.x) * dcs), static_cast<float>(cy + static_cast<double>(tip.y) * dcs), wz};
            const schema::Vec3 p_barb{static_cast<float>(cx + static_cast<double>(barb.x) * dcs), static_cast<float>(cy + static_cast<double>(barb.y) * dcs), wz};
            const ui::Color acol = ui::Color::rgba(0.98f, 0.92f, 0.45f, 0.95f);
            r.add(GizmoKind::Line, p_tail, p_tip, {}, 1.5f, acol);
            r.add(GizmoKind::Line, p_tip, p_barb, {}, 1.5f, acol);
        }
    }
}

std::size_t scene_2d_overlay_last_scanned_entities(const Session& s) noexcept {
    const OverlayEntityCache* c = find_overlay_entity_cache(s);
    return c != nullptr ? c->last_scanned : 0;
}

void paint_scene_2d_drop(Session& s, ui::DrawList& out, const ui::Rect& view, const std::array<float, 3>& at, const std::array<float, 2>& size) {
    const Camera ec = effective_scene_camera(s, view.width, view.height);
    const float hw = size[0] > 0.0f ? size[0] * 0.5f : 0.5f;
    const float hh = size[1] > 0.0f ? size[1] * 0.5f : 0.5f;
    const std::array<std::array<float, 3>, 4> corners{{
        {at[0] - hw, at[1] - hh, at[2]},
        {at[0] + hw, at[1] - hh, at[2]},
        {at[0] + hw, at[1] + hh, at[2]},
        {at[0] - hw, at[1] + hh, at[2]},
    }};
    std::vector<float> pts;
    pts.reserve(8);
    for (const auto& c : corners) {
        float sx = 0, sy = 0, depth = 0;
        if (!world_to_view(ec, view.width, view.height, c.data(), sx, sy, depth)) return;
        pts.push_back(view.x + sx);
        pts.push_back(view.y + sy);
    }
    const ui::Color accent = ui::Color::rgba(0.30f, 0.62f, 1.0f, 0.95f);
    out.polyline(pts, 2.0f, accent, true);
}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("rect.size", "Rect Size", "Entity", "", "reads or sets the selected 2D entity's local width and height in metres or artwork pixels; one undo step", jage::editor::kRectSize, &jage::editor::rect_size_command, true, true, true, None);
