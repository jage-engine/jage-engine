#include "scene_2d_overlay.hpp"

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
            out.ref_w = std::clamp(static_cast<std::uint32_t>(std::llround(v->as_double())), 1u, 16384u);
        if (const Value* v = c2->second.find("reference_height"); v != nullptr && v->is_number() && v->as_double() >= 1.0)
            out.ref_h = std::clamp(static_cast<std::uint32_t>(std::llround(v->as_double())), 1u, 16384u);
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
                if (const Value* w = pl->find("default_width"); w != nullptr && w->is_number() && w->as_double() >= 8.0) pw = static_cast<std::uint32_t>(std::llround(w->as_double()));
                if (const Value* h = pl->find("default_height"); h != nullptr && h->is_number() && h->as_double() >= 8.0) ph = static_cast<std::uint32_t>(std::llround(h->as_double()));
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
        out_w = std::clamp(static_cast<std::uint32_t>(std::llround(w)), 8u, 8192u);
        out_h = std::clamp(static_cast<std::uint32_t>(std::llround(h)), 8u, 8192u);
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

void paint_scene_2d_overlay(Session& s, ui::DrawList& out, const ui::Rect& view) {
    if (!s.camera.mode_2d || !s.overlays || view.width <= 1.0f || view.height <= 1.0f) return;
    const Camera ec = effective_scene_camera(s, view.width, view.height);
    const Scene2DCameraInfo cam = scene_2d_camera_info(s);
    const float world_per_pt = (2.0f * ec.ortho_size) / view.height;
    const float half_w = world_per_pt * view.width * 0.5f;
    const float half_h = ec.ortho_size;
    const float x_lo = ec.x - half_w, x_hi = ec.x + half_w;
    const float y_lo = ec.y - half_h, y_hi = ec.y + half_h;
    const auto to_sx = [&](float wx) { return view.x + view.width * 0.5f + (wx - ec.x) / world_per_pt; };
    const auto to_sy = [&](float wy) { return view.y + view.height * 0.5f - (wy - ec.y) / world_per_pt; };

    // 1. Pixel grid when an artwork pixel is at least 8 screen points wide.
    const float pts_per_px = 1.0f / std::max(1e-6f, world_per_pt * cam.ppu);
    if (pts_per_px >= 8.0f) {
        const float alpha = std::clamp((pts_per_px - 8.0f) / 16.0f, 0.0f, 1.0f) * 0.10f + 0.06f;
        const ui::Color minor = ui::Color::rgba(1.0f, 1.0f, 1.0f, alpha);
        const ui::Color major = ui::Color::rgba(1.0f, 1.0f, 1.0f, std::min(0.32f, alpha * 2.2f));
        const int ppu_i = std::max(1, static_cast<int>(std::lround(cam.ppu)));
        const int ix0 = static_cast<int>(std::floor(x_lo * cam.ppu));
        const int ix1 = static_cast<int>(std::ceil(x_hi * cam.ppu));
        const int iy0 = static_cast<int>(std::floor(y_lo * cam.ppu));
        const int iy1 = static_cast<int>(std::ceil(y_hi * cam.ppu));
        if (ix1 - ix0 <= 512) {
            for (int ix = ix0; ix <= ix1; ++ix) {
                const float sx = to_sx(static_cast<float>(ix) / cam.ppu);
                out.line(sx, view.y, sx, view.y + view.height, 1.0f, (ix % ppu_i == 0) ? major : minor);
            }
        }
        if (iy1 - iy0 <= 512) {
            for (int iy = iy0; iy <= iy1; ++iy) {
                const float sy = to_sy(static_cast<float>(iy) / cam.ppu);
                out.line(view.x, sy, view.x + view.width, sy, 1.0f, (iy % ppu_i == 0) ? major : minor);
            }
        }
    }

    // 2. Cell grid of the chosen TileLayer2D.
    float tile_origin[2] = {0.0f, 0.0f};
    float cell_size = 1.0f;
    if (active_tile_layer_grid(s, tile_origin, cell_size, true)) {
        const float pts_per_cell = cell_size / std::max(1e-6f, world_per_pt);
        if (pts_per_cell >= 6.0f) {
            const ui::Color cell_col = ui::Color::rgba(0.35f, 0.78f, 0.98f, 0.28f);
            const ui::Color chunk_col = ui::Color::rgba(0.35f, 0.78f, 0.98f, 0.55f);
            const int cx0 = static_cast<int>(std::floor((x_lo - tile_origin[0]) / cell_size));
            const int cx1 = static_cast<int>(std::ceil((x_hi - tile_origin[0]) / cell_size));
            const int cy0 = static_cast<int>(std::floor((y_lo - tile_origin[1]) / cell_size));
            const int cy1 = static_cast<int>(std::ceil((y_hi - tile_origin[1]) / cell_size));
            if (cx1 - cx0 <= 512) {
                for (int cx = cx0; cx <= cx1; ++cx) {
                    const float sx = to_sx(tile_origin[0] + static_cast<float>(cx) * cell_size);
                    out.line(sx, view.y, sx, view.y + view.height, (cx % 16 == 0) ? 1.5f : 1.0f, (cx % 16 == 0) ? chunk_col : cell_col);
                }
            }
            if (cy1 - cy0 <= 512) {
                for (int cy = cy0; cy <= cy1; ++cy) {
                    const float sy = to_sy(tile_origin[1] + static_cast<float>(cy) * cell_size);
                    out.line(view.x, sy, view.x + view.width, sy, (cy % 16 == 0) ? 1.5f : 1.0f, (cy % 16 == 0) ? chunk_col : cell_col);
                }
            }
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

    // 5. Rect tool size readout in pixels beside metres.
    if (s.tool == "rect" && !s.selection().empty()) {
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
