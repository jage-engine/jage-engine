// Scene view component icons, light/camera gizmos, draggable light handles, and live camera PiP preview.
#include "jage/editor/scene_gizmos.hpp"
#include "gizmo_batches.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/weather/weather.hpp"
#include "scene_2d_overlay.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kHandlePickRadius = 11.0f;
constexpr float kIconBadgeRadius = 11.0f;
constexpr float kPreviewAspect = 16.0f / 9.0f;
constexpr std::string_view kStateKey = "editor.scene_gizmos";

struct V3 {
    float x = 0, y = 0, z = 0;
};

V3 operator+(V3 a, V3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float length(V3 a) noexcept { return std::sqrt(dot(a, a)); }
V3 normalize(V3 a, V3 fallback = {0, 0, -1}) noexcept {
    const float l = length(a);
    return l > 1e-6f ? a * (1.0f / l) : fallback;
}

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}

float json_float(const Value& o, std::string_view key, float fallback) noexcept {
    const Value* v = o.find(key);
    return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback;
}

bool json_bool(const Value& o, std::string_view key, bool fallback) noexcept {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == Type::Bool ? v->as_bool() : fallback;
}

V3 json_vec3(const Value& o, std::string_view key, V3 fallback) noexcept {
    const Value* v = o.find(key);
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return fallback;
    const Array& a = v->as_array();
    if (!a[0].is_number() || !a[1].is_number() || !a[2].is_number()) return fallback;
    return {static_cast<float>(a[0].as_double()), static_cast<float>(a[1].as_double()), static_cast<float>(a[2].as_double())};
}

ui::Color json_color(const Value& o, std::string_view key, ui::Color fallback) noexcept {
    const Value* v = o.find(key);
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return fallback;
    const Array& a = v->as_array();
    if (!a[0].is_number() || !a[1].is_number() || !a[2].is_number()) return fallback;
    const float alpha = a.size() >= 4 && a[3].is_number() ? static_cast<float>(a[3].as_double()) : 1.0f;
    return ui::Color::rgba(std::clamp(static_cast<float>(a[0].as_double()), 0.0f, 1.0f),
                           std::clamp(static_cast<float>(a[1].as_double()), 0.0f, 1.0f),
                           std::clamp(static_cast<float>(a[2].as_double()), 0.0f, 1.0f),
                           std::clamp(alpha, 0.0f, 1.0f));
}

enum class ParsedLightKind : std::uint8_t { Directional = 0, Point = 1, Spot = 2 };

struct LightData {
    ParsedLightKind kind = ParsedLightKind::Directional;
    ui::Color color = ui::Color::rgba(1.0f, 0.96f, 0.86f, 1.0f);
    float range = 10.0f;
    float spot_angle = 45.0f;
    float spot_blend = 0.2f;
    float source_angle = 0.0f;
    float source_radius = 0.0f;
};

LightData parse_light(const Value& v) noexcept {
    LightData d;
    if (const Value* k = v.find("kind")) {
        if (k->type() == Type::String) {
            const std::string& s = k->as_string();
            if (s == "Point") d.kind = ParsedLightKind::Point;
            else if (s == "Spot") d.kind = ParsedLightKind::Spot;
            else d.kind = ParsedLightKind::Directional;
        } else if (k->is_number()) {
            const int n = static_cast<int>(k->as_double());
            if (n == 1) d.kind = ParsedLightKind::Point;
            else if (n == 2) d.kind = ParsedLightKind::Spot;
            else d.kind = ParsedLightKind::Directional;
        }
    }
    d.color = json_color(v, "color", d.color);
    d.range = std::clamp(json_float(v, "range", 10.0f), 0.05f, 10000.0f);
    d.spot_angle = std::clamp(json_float(v, "spot_angle", 45.0f), 1.0f, 179.0f);
    d.spot_blend = std::clamp(json_float(v, "spot_blend", 0.2f), 0.0f, 1.0f);
    d.source_angle = std::clamp(json_float(v, "source_angle", 0.0f), 0.0f, 15.0f);
    d.source_radius = std::clamp(json_float(v, "source_radius", 0.0f), 0.0f, 10.0f);
    return d;
}

struct FrameBasis {
    V3 origin;
    V3 right;
    V3 up;
    V3 forward;
};

FrameBasis basis_of(const scene::Mat4& m) noexcept {
    FrameBasis b;
    b.origin = {m.at(0, 3), m.at(1, 3), m.at(2, 3)};
    b.right = normalize({m.at(0, 0), m.at(1, 0), m.at(2, 0)}, {1, 0, 0});
    b.up = normalize({m.at(0, 1), m.at(1, 1), m.at(2, 1)}, {0, 1, 0});
    b.forward = normalize({-m.at(0, 2), -m.at(1, 2), -m.at(2, 2)}, {0, 0, -1});
    // Orthonormalise so non-uniform parent scale never skews light or camera gizmo geometry.
    b.up = normalize(b.up - b.forward * dot(b.up, b.forward), {0, 1, 0});
    b.right = normalize(cross(b.forward, b.up), {1, 0, 0});
    b.up = normalize(cross(b.right, b.forward), {0, 1, 0});
    return b;
}

struct IconEntity {
    scene::LocalId id;
    ComponentIconKind kind = ComponentIconKind::None;
    ui::Color tint;
};

struct SceneGizmosState final : CommandState {
    std::vector<IconEntity> icons;  // the entities of `icon_doc` with an icon at `icon_revision`; Play Mode reads them anew
    scene::LocalId sky_id{}, sun_id{};
    weather::Sky sky;
    const scene::Document* icon_doc = nullptr;
    std::uint64_t icon_revision = 0, icon_project = 0;
    LightGizmoHandle hot = LightGizmoHandle::None;
    LightGizmoHandle active = LightGizmoHandle::None;
    scene::LocalId drag_entity{};
    bool drag_started = false;
    bool drag_wrote = false;
    float down_x = 0, down_y = 0;
    LightData start_light{};
    FrameBasis start_basis{};
};

SceneGizmosState& gizmos_state(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state(kStateKey);
    if (st == nullptr) st = std::make_unique<SceneGizmosState>();
    return static_cast<SceneGizmosState&>(*st);
}

bool concealed(const Session& s, const scene::Document& doc, scene::LocalId id) {
    return !s.playing() && mark_of(s.edit_marks.hidden, doc, id) != Mark::None;
}

bool locked(const Session& s, const scene::Document& doc, scene::LocalId id) {
    return !s.playing() && mark_of(s.edit_marks.locked, doc, id) != Mark::None;
}

// Projects world points through world_to_view so both perspective and orthographic Scene views align with picking and dragging.
struct ScreenProjector {
    ui::Rect r;
    Camera cam;
    bool project(V3 p, float& sx, float& sy, float& depth) const noexcept {
        const float w[3] = {p.x, p.y, p.z};
        if (!world_to_view(cam, r.width, r.height, w, sx, sy, depth)) return false;
        sx += r.x;
        sy += r.y;
        return true;
    }
};

void draw_segment(GizmoRecorder& out, V3 a, V3 b, float width, ui::Color c) {
    out.add(GizmoKind::Line, {a.x,a.y,a.z}, {b.x,b.y,b.z}, {}, width, c);
}

void draw_circle_3d(GizmoRecorder& out, V3 center, V3 u, V3 v, float radius, int segments, float width, ui::Color c) {
    if (radius <= 1e-4f || segments < 4) return;
    V3 prev = center + u * radius;
    for (int i = 1; i <= segments; ++i) {
        const float a = kTwoPi * static_cast<float>(i) / static_cast<float>(segments);
        const V3 cur = center + u * (std::cos(a) * radius) + v * (std::sin(a) * radius);
        draw_segment(out, prev, cur, width, c);
        prev = cur;
    }
}

void draw_arc_3d(GizmoRecorder& out, V3 center, V3 axis_a, V3 axis_b, float radius, float a0, float a1, int segments, float width, ui::Color c) {
    if (radius <= 1e-4f || segments < 2) return;
    V3 prev = center + axis_a * (std::cos(a0) * radius) + axis_b * (std::sin(a0) * radius);
    for (int i = 1; i <= segments; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(segments);
        const float a = a0 + (a1 - a0) * t;
        const V3 cur = center + axis_a * (std::cos(a) * radius) + axis_b * (std::sin(a) * radius);
        draw_segment(out, prev, cur, width, c);
        prev = cur;
    }
}

void draw_arrow_3d(GizmoRecorder& out, V3 from, V3 to, V3 side_a, V3 side_b, float head_len, float width, ui::Color c) {
    draw_segment(out, from, to, width, c);
    const V3 dir = normalize(to - from);
    const V3 base = to - dir * head_len;
    const float wing = head_len * 0.42f;
    draw_segment(out, to, base + side_a * wing, width, c);
    draw_segment(out, to, base - side_a * wing, width, c);
    draw_segment(out, to, base + side_b * wing, width * 0.85f, c);
    draw_segment(out, to, base - side_b * wing, width * 0.85f, c);
}

void draw_box_3d(GizmoRecorder& out, V3 center, V3 rx, V3 ry, V3 rz, V3 half, float width, ui::Color c) {
    const V3 x = rx * half.x, y = ry * half.y, z = rz * half.z;
    const V3 p[8] = {
        center - x - y - z, center + x - y - z, center + x + y - z, center - x + y - z,
        center - x - y + z, center + x - y + z, center + x + y + z, center - x + y + z,
    };
    constexpr int kEdges[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    for (const auto& e : kEdges) draw_segment(out, p[e[0]], p[e[1]], width, c);
}

void draw_screen_circle(ui::DrawList& out, float cx, float cy, float radius, int segs, ui::Color fill, bool filled, float stroke_w = 1.4f) {
    std::vector<float> pts;
    pts.reserve(static_cast<std::size_t>(segs) * 2);
    for (int i = 0; i < segs; ++i) {
        const float a = kTwoPi * static_cast<float>(i) / static_cast<float>(segs);
        pts.push_back(cx + std::cos(a) * radius);
        pts.push_back(cy + std::sin(a) * radius);
    }
    if (filled) out.polygon(pts, fill);
    else out.polyline(pts, stroke_w, fill, true);
}

void draw_handle_diamond(ui::DrawList& out, float sx, float sy, bool lit, ui::Color accent) {
    const float h = lit ? 5.5f : 4.2f;
    const float halo[8] = {sx, sy - (h + 1.5f), sx + (h + 1.5f), sy, sx, sy + (h + 1.5f), sx - (h + 1.5f), sy};
    out.polygon(halo, ui::Color::rgba(0.08f, 0.10f, 0.13f, 0.92f));
    const float diamond[8] = {sx, sy - h, sx + h, sy, sx, sy + h, sx - h, sy};
    out.polygon(diamond, lit ? ui::Color::rgba(1.0f, 0.97f, 0.78f, 1.0f) : accent);
    if (lit) draw_screen_circle(out, sx, sy, 8.5f, 16, ui::Color::rgba(1.0f, 0.92f, 0.55f, 0.85f), false, 1.5f);
}

ui::Color light_tint(const ui::Color& raw) noexcept {
    // Keep very dark or saturated lights legible against dark and bright backgrounds alike.
    const float r = std::clamp(raw.r * 0.65f + 0.35f, 0.35f, 1.0f);
    const float g = std::clamp(raw.g * 0.65f + 0.32f, 0.32f, 1.0f);
    const float b = std::clamp(raw.b * 0.65f + 0.18f, 0.18f, 1.0f);
    return ui::Color::rgba(r, g, b, 1.0f);
}

void draw_component_icon(ui::DrawList& out, ComponentIconKind kind, float cx, float cy, bool selected, ui::Color tint) {
    const float rad = kIconBadgeRadius;
    const ui::Color bg = selected ? ui::Color::rgba(0.16f, 0.15f, 0.11f, 0.90f) : ui::Color::rgba(0.11f, 0.13f, 0.16f, 0.80f);
    const ui::Color rim = selected ? ui::Color::rgba(1.0f, 0.78f, 0.24f, 0.98f) : ui::Color::rgba(0.75f, 0.80f, 0.88f, 0.42f);
    draw_screen_circle(out, cx, cy, rad, 20, bg, true);
    draw_screen_circle(out, cx, cy, rad, 20, rim, false, selected ? 1.8f : 1.1f);

    switch (kind) {
        case ComponentIconKind::LightDirectional: {
            const ui::Color c = ui::Color::rgba(tint.r, tint.g, tint.b, 0.98f);
            draw_screen_circle(out, cx, cy, 3.6f, 12, c, true);
            for (int i = 0; i < 8; ++i) {
                const float a = kTwoPi * static_cast<float>(i) / 8.0f;
                out.line(cx + std::cos(a) * 5.2f, cy + std::sin(a) * 5.2f,
                         cx + std::cos(a) * 8.1f, cy + std::sin(a) * 8.1f, 1.4f, c);
            }
            break;
        }
        case ComponentIconKind::LightPoint: {
            const ui::Color c = ui::Color::rgba(tint.r, tint.g, tint.b, 0.98f);
            draw_screen_circle(out, cx, cy - 1.4f, 4.1f, 14, c, true);
            const float cap_r[4] = {1, 1, 1.5f, 1.5f};
            out.rect(ui::Rect{cx - 2.3f, cy + 3.0f, 4.6f, 2.2f}, ui::Color::rgba(0.76f, 0.80f, 0.86f, 0.95f), cap_r);
            out.line(cx - 1.6f, cy + 6.1f, cx + 1.6f, cy + 6.1f, 1.4f, ui::Color::rgba(0.76f, 0.80f, 0.86f, 0.95f));
            for (int i = 0; i < 5; ++i) {
                const float a = -kPi * 0.95f + static_cast<float>(i) * (kPi * 0.90f / 4.0f);
                out.line(cx + std::cos(a) * 5.8f, cy - 1.4f + std::sin(a) * 5.8f,
                         cx + std::cos(a) * 7.8f, cy - 1.4f + std::sin(a) * 7.8f, 1.2f, c);
            }
            break;
        }
        case ComponentIconKind::LightSpot: {
            const ui::Color c = ui::Color::rgba(tint.r, tint.g, tint.b, 0.98f);
            const float lamp[8] = {cx - 2.2f, cy - 6.8f, cx + 2.2f, cy - 6.8f, cx + 4.4f, cy - 1.0f, cx - 4.4f, cy - 1.0f};
            out.polygon(lamp, c);
            out.line(cx - 3.6f, cy + 0.4f, cx - 6.6f, cy + 6.4f, 1.4f, c);
            out.line(cx, cy + 0.4f, cx, cy + 7.2f, 1.4f, c);
            out.line(cx + 3.6f, cy + 0.4f, cx + 6.6f, cy + 6.4f, 1.4f, c);
            break;
        }
        case ComponentIconKind::Camera: {
            const ui::Color c = ui::Color::rgba(0.88f, 0.93f, 1.0f, 0.98f);
            const float rr[4] = {1.5f, 1.5f, 1.5f, 1.5f};
            out.rect(ui::Rect{cx - 6.8f, cy - 2.8f, 8.6f, 6.6f}, c, rr);
            const float lens[8] = {cx + 1.8f, cy - 1.2f, cx + 6.6f, cy - 3.4f, cx + 6.6f, cy + 4.4f, cx + 1.8f, cy + 2.2f};
            out.polygon(lens, c);
            draw_screen_circle(out, cx - 4.5f, cy - 5.2f, 2.0f, 10, c, true);
            draw_screen_circle(out, cx - 0.5f, cy - 5.2f, 2.0f, 10, c, true);
            break;
        }
        case ComponentIconKind::Audio: {
            const ui::Color c = ui::Color::rgba(0.42f, 0.86f, 0.96f, 0.98f);
            const float speaker[12] = {
                cx - 6.6f, cy - 2.2f, cx - 3.4f, cy - 2.2f, cx + 0.6f, cy - 5.8f,
                cx + 0.6f, cy + 5.8f, cx - 3.4f, cy + 2.2f, cx - 6.6f, cy + 2.2f,
            };
            out.polygon(speaker, c);
            for (const float ar : {3.2f, 5.8f}) {
                std::vector<float> arc;
                for (int i = 0; i <= 8; ++i) {
                    const float a = -0.85f + 1.70f * static_cast<float>(i) / 8.0f;
                    arc.push_back(cx + 1.2f + std::cos(a) * ar);
                    arc.push_back(cy + std::sin(a) * ar);
                }
                out.polyline(arc, 1.4f, c, false);
            }
            break;
        }
        case ComponentIconKind::ReflectionProbe: {
            const ui::Color body = ui::Color::rgba(0.68f, 0.78f, 0.92f, 0.96f);
            const ui::Color hi = ui::Color::rgba(0.96f, 0.98f, 1.0f, 0.96f);
            draw_screen_circle(out, cx, cy, 6.2f, 16, body, false, 1.5f);
            draw_screen_circle(out, cx - 1.8f, cy - 1.8f, 2.0f, 10, hi, true);
            std::vector<float> eq;
            for (int i = 0; i <= 12; ++i) {
                const float a = kPi * static_cast<float>(i) / 12.0f;
                eq.push_back(cx - std::cos(a) * 6.0f);
                eq.push_back(cy + std::sin(a) * 2.2f);
            }
            out.polyline(eq, 1.2f, hi, false);
            break;
        }
        case ComponentIconKind::DecalProjector: {
            const ui::Color c = ui::Color::rgba(0.82f, 0.56f, 0.98f, 0.98f);
            const float bw[4] = {1.4f, 1.4f, 1.4f, 1.4f};
            out.border(ui::Rect{cx - 5.5f, cy - 5.5f, 11.0f, 11.0f}, c, bw, nullptr);
            out.line(cx, cy - 3.5f, cx, cy + 3.2f, 1.5f, c);
            out.line(cx - 2.8f, cy + 0.6f, cx, cy + 3.4f, 1.5f, c);
            out.line(cx + 2.8f, cy + 0.6f, cx, cy + 3.4f, 1.5f, c);
            break;
        }
        case ComponentIconKind::Effect: {
            const ui::Color c = ui::Color::rgba(0.46f, 0.92f, 0.76f, 0.98f);
            const float star[16] = {
                cx, cy - 6.8f, cx + 1.8f, cy - 1.8f, cx + 6.8f, cy, cx + 1.8f, cy + 1.8f,
                cx, cy + 6.8f, cx - 1.8f, cy + 1.8f, cx - 6.8f, cy, cx - 1.8f, cy - 1.8f,
            };
            out.polygon(star, c);
            break;
        }
        case ComponentIconKind::None:
            break;
    }
}

struct HandlePoint {
    LightGizmoHandle handle = LightGizmoHandle::None;
    V3 world;
};

void collect_light_handles(const LightData& light, const FrameBasis& b, std::vector<HandlePoint>& out) {
    out.clear();
    if (light.kind == ParsedLightKind::Point) {
        out.push_back({LightGizmoHandle::PointRangePosX, b.origin + b.right * light.range});
        out.push_back({LightGizmoHandle::PointRangeNegX, b.origin - b.right * light.range});
        out.push_back({LightGizmoHandle::PointRangePosY, b.origin + b.up * light.range});
        out.push_back({LightGizmoHandle::PointRangeNegY, b.origin - b.up * light.range});
        out.push_back({LightGizmoHandle::PointRangePosZ, b.origin + b.forward * light.range});
        out.push_back({LightGizmoHandle::PointRangeNegZ, b.origin - b.forward * light.range});
        return;
    }
    if (light.kind == ParsedLightKind::Spot) {
        const float half_outer = light.spot_angle * kPi / 360.0f;
        const float cos_o = std::cos(half_outer), sin_o = std::sin(half_outer);
        const V3 outer_c = b.origin + b.forward * (light.range * cos_o);
        const float outer_r = light.range * sin_o;
        out.push_back({LightGizmoHandle::SpotRange, b.origin + b.forward * light.range});
        out.push_back({LightGizmoHandle::SpotAnglePosX, outer_c + b.right * outer_r});
        out.push_back({LightGizmoHandle::SpotAngleNegX, outer_c - b.right * outer_r});
        out.push_back({LightGizmoHandle::SpotAnglePosY, outer_c + b.up * outer_r});
        out.push_back({LightGizmoHandle::SpotAngleNegY, outer_c - b.up * outer_r});
        const float half_inner = half_outer * (1.0f - light.spot_blend);
        const V3 inner_c = b.origin + b.forward * (light.range * std::cos(half_inner));
        const float inner_r = light.range * std::sin(half_inner);
        out.push_back({LightGizmoHandle::SpotInnerPosX, inner_c + b.right * inner_r});
        out.push_back({LightGizmoHandle::SpotInnerPosY, inner_c + b.up * inner_r});
        return;
    }
}

void draw_sun_compass(GizmoRecorder& out, const weather::Sky& sky, V3 origin, float radius) {
    double sn, cs;
    core::detmath::sincos(static_cast<double>(sky.north_degrees) * 3.14159265358979323846 / 180, sn, cs);
    const V3 north{static_cast<float>(sn), 0, -static_cast<float>(cs)};
    const V3 east = V3{static_cast<float>(cs), 0, static_cast<float>(sn)} * (sky.mirror_east ? -1.0f : 1.0f);
    const auto red = ui::Color::rgba(1, 0.36f, 0.24f, 1), white = ui::Color::rgba(1, 1, 1, 0.9f);
    draw_circle_3d(out, origin, north, east, radius, 36, 1.2f, white);
    draw_arrow_3d(out, origin, origin + north * radius, east, {0, 1, 0}, radius * 0.28f, 2, red);
    draw_segment(out, origin + east * (radius * 0.7f), origin + east * radius, 2, white);
    const auto letter = [&](V3 direction, char mark, ui::Color color) {
        const auto at = origin + direction * (radius * 1.18f);
        auto& text = out.batch.text;
        out.add(GizmoKind::Label, {at.x, at.y, at.z}, {}, {}, 1, color, static_cast<std::uint32_t>(text.size()), 1);
        text.push_back(mark);
    };
    letter(north, 'N', red);
    letter(east, 'E', white);
}

void paint_light_gizmo(Session& s, GizmoRecorder& out, const Camera& camera, scene::LocalId id, const scene::Document& doc, const Value& light_val, const weather::Sky* sky) {
    float rt[3], up[3], fw[3], eye[3];
    camera_axes(camera, rt, up, fw);
    camera_render_eye(camera, eye);
    const LightData light = parse_light(light_val);
    FrameBasis b = basis_of(document_matrix(s, doc, id));
    const ui::Color base = light_tint(light.color);
    const ui::Color wire = ui::Color::rgba(base.r, base.g, base.b, 0.88f);
    const ui::Color soft = ui::Color::rgba(base.r, base.g, base.b, 0.48f);

    if (light.kind == ParsedLightKind::Point) {
        draw_circle_3d(out, b.origin, b.right, b.up, light.range, 56, 1.5f, wire);
        draw_circle_3d(out, b.origin, b.right, b.forward, light.range, 56, 1.5f, wire);
        draw_circle_3d(out, b.origin, b.up, b.forward, light.range, 56, 1.5f, wire);
        const V3 to_cam = camera.orthographic ? V3{-fw[0], -fw[1], -fw[2]} : normalize(V3{eye[0], eye[1], eye[2]} - b.origin, {0, 0, 1});
        const V3 ref = std::fabs(to_cam.y) < 0.9f ? V3{0, 1, 0} : V3{1, 0, 0};
        const V3 su = normalize(cross(ref, to_cam), {1, 0, 0});
        const V3 sv = normalize(cross(to_cam, su), {0, 1, 0});
        draw_circle_3d(out, b.origin, su, sv, light.range, 56, 1.1f, soft);
        if (light.source_radius > 0.005f) {
            draw_circle_3d(out, b.origin, su, sv, light.source_radius, 32, 1.2f, soft);
        }
    } else if (light.kind == ParsedLightKind::Spot) {
        const float half_outer = light.spot_angle * kPi / 360.0f;
        const float cos_o = std::cos(half_outer), sin_o = std::sin(half_outer);
        const V3 outer_c = b.origin + b.forward * (light.range * cos_o);
        const float outer_r = light.range * sin_o;
        draw_circle_3d(out, outer_c, b.right, b.up, outer_r, 56, 1.7f, wire);
        for (const V3 rim : {outer_c + b.right * outer_r, outer_c - b.right * outer_r, outer_c + b.up * outer_r, outer_c - b.up * outer_r}) {
            draw_segment(out, b.origin, rim, 1.5f, wire);
        }
        draw_arc_3d(out, b.origin, b.forward, b.right, light.range, -half_outer, half_outer, 28, 1.2f, soft);
        draw_arc_3d(out, b.origin, b.forward, b.up, light.range, -half_outer, half_outer, 28, 1.2f, soft);
        draw_segment(out, b.origin, b.origin + b.forward * light.range, 1.1f, soft);
        if (light.spot_blend > 0.005f && light.spot_blend < 0.995f) {
            const float half_inner = half_outer * (1.0f - light.spot_blend);
            const V3 inner_c = b.origin + b.forward * (light.range * std::cos(half_inner));
            const float inner_r = light.range * std::sin(half_inner);
            draw_circle_3d(out, inner_c, b.right, b.up, inner_r, 44, 1.3f, soft);
            for (const V3 rim : {inner_c + b.right * inner_r, inner_c - b.right * inner_r, inner_c + b.up * inner_r, inner_c - b.up * inner_r}) {
                draw_segment(out, b.origin, rim, 1.0f, soft);
            }
        }
    } else if (light.kind == ParsedLightKind::Directional) {
        const float dist = camera.orthographic ? std::max(1.5f, camera.ortho_size * 2.0f) : std::max(1.5f, length(V3{eye[0], eye[1], eye[2]} - b.origin));
        const float ring_r = std::clamp(dist * 0.08f, 0.35f, 1.8f);
        const float ray_len = std::clamp(dist * 0.32f, 1.4f, 6.0f);
        if (sky != nullptr) {
            const auto body = weather::sun_direction(*sky, static_cast<double>(sky->time_of_day));
            b.forward = {-body.x, -body.y, -body.z};
            b.right = normalize(cross(b.forward, {0, 1, 0}), {1, 0, 0});
            b.up = normalize(cross(b.right, b.forward));
            draw_sun_compass(out, *sky, b.origin, ring_r * 1.5f);
        }
        draw_circle_3d(out, b.origin, b.right, b.up, ring_r, 36, 1.6f, wire);
        draw_arrow_3d(out, b.origin, b.origin + b.forward * (ray_len * 1.15f), b.right, b.up, ray_len * 0.14f, 1.8f, wire);
        for (int i = 0; i < 8; ++i) {
            const float a = kTwoPi * static_cast<float>(i) / 8.0f;
            const V3 start = b.origin + b.right * (std::cos(a) * ring_r) + b.up * (std::sin(a) * ring_r);
            draw_arrow_3d(out, start, start + b.forward * ray_len, b.right, b.up, ray_len * 0.10f, 1.3f, soft);
        }
        if (light.source_angle > 0.05f) {
            const float spread = std::tan(light.source_angle * kPi / 360.0f) * ray_len;
            draw_circle_3d(out, b.origin + b.forward * ray_len, b.right, b.up, ring_r + spread, 36, 1.0f, soft);
        }
    }


}

void paint_camera_gizmo(Session& s, GizmoRecorder& out, scene::LocalId id, const scene::Document& doc, const Value& cam_val) {
    const FrameBasis b = basis_of(document_matrix(s, doc, id));
    const bool ortho = json_bool(cam_val, "orthographic", false);
    const float fov = std::clamp(json_float(cam_val, "fov", 60.0f), 1.0f, 179.0f);
    const float near_d = std::clamp(json_float(cam_val, "near_plane", 0.1f), 0.01f, 500.0f);
    const float raw_far = std::max(near_d + 0.1f, json_float(cam_val, "far_plane", 1000.0f));
    const float aspect = json_float(cam_val, "aspect", 0.0f) > 0.05f ? json_float(cam_val, "aspect", kPreviewAspect) : kPreviewAspect;
    const float ortho_h = std::clamp(json_float(cam_val, "ortho_size", 5.0f), 0.05f, 10000.0f);
    // Cap visual far box so a 1000m camera still renders a readable frustum while keeping exact FOV slope.
    const float draw_far = std::min(raw_far, std::max(near_d + 8.0f, 32.0f));

    auto slice = [&](float d, V3 corners[4]) {
        const float hh = ortho ? ortho_h : d * std::tan(fov * kPi / 360.0f);
        const float hw = hh * aspect;
        const V3 c = b.origin + b.forward * d;
        corners[0] = c - b.right * hw - b.up * hh;
        corners[1] = c + b.right * hw - b.up * hh;
        corners[2] = c + b.right * hw + b.up * hh;
        corners[3] = c - b.right * hw + b.up * hh;
    };

    V3 nc[4], fc[4];
    slice(near_d, nc);
    slice(draw_far, fc);

    const ui::Color near_col = ui::Color::rgba(0.42f, 0.78f, 1.0f, 0.96f);
    const ui::Color edge_col = ui::Color::rgba(0.86f, 0.91f, 0.98f, 0.84f);
    const ui::Color far_col = ui::Color::rgba(0.76f, 0.82f, 0.92f, 0.62f);

    for (int i = 0; i < 4; ++i) {
        draw_segment(out, nc[i], nc[(i + 1) % 4], 1.7f, near_col);
        draw_segment(out, fc[i], fc[(i + 1) % 4], 1.4f, far_col);
        draw_segment(out, nc[i], fc[i], 1.5f, edge_col);
    }

    // Compact reference frame and filled top up-triangle so camera orientation and roll read cleanly.
    const float ref_d = std::min(draw_far * 0.25f, std::clamp(near_d * 3.0f, 0.75f, 1.35f));
    if (ref_d > near_d + 0.08f && ref_d < draw_far - 0.25f) {
        V3 rc[4];
        slice(ref_d, rc);
        const ui::Color mid_col = ui::Color::rgba(0.70f, 0.82f, 0.96f, 0.36f);
        for (int i = 0; i < 4; ++i) draw_segment(out, rc[i], rc[(i + 1) % 4], 1.1f, mid_col);
        const float top_w = length(rc[2] - rc[3]) * 0.24f;
        const float tri_h = top_w * 0.62f;
        const V3 top_mid = (rc[2] + rc[3]) * 0.5f;
        const V3 t0 = top_mid - b.right * (top_w * 0.5f) + b.up * (tri_h * 0.16f);
        const V3 t1 = top_mid + b.right * (top_w * 0.5f) + b.up * (tri_h * 0.16f);
        const V3 t2 = top_mid + b.up * (tri_h * 1.16f);
        out.add(GizmoKind::Triangle, {t0.x,t0.y,t0.z}, {t1.x,t1.y,t1.z}, {t2.x,t2.y,t2.z}, 1, ui::Color::rgba(0.42f,0.78f,1,0.26f));
        draw_segment(out, t0, t1, 1.6f, near_col);
        draw_segment(out, t1, t2, 1.6f, near_col);
        draw_segment(out, t2, t0, 1.6f, near_col);
    }
}

void paint_probe_or_decal_gizmo(Session& s, GizmoRecorder& out, scene::LocalId id, const scene::Document& doc, const scene::Entity& ent) {
    const FrameBasis b = basis_of(document_matrix(s, doc, id));
    if (const auto rp = ent.components.find("ReflectionProbe"); rp != ent.components.end()) {
        out.begin(id, "ReflectionProbe");
        const V3 size = json_vec3(rp->second, "box_size", {10.0f, 10.0f, 10.0f});
        const V3 offset = json_vec3(rp->second, "box_offset", {0.0f, 0.0f, 0.0f});
        const V3 center = b.origin + b.right * offset.x + b.up * offset.y - b.forward * offset.z;
        draw_box_3d(out, center, b.right, b.up, b.forward, {size.x * 0.5f, size.y * 0.5f, size.z * 0.5f}, 1.4f, ui::Color::rgba(0.62f, 0.82f, 0.98f, 0.78f));
    }
    if (const auto dp = ent.components.find("DecalProjector"); dp != ent.components.end()) {
        out.begin(id, "DecalProjector");
        const V3 size = json_vec3(dp->second, "size", {2.0f, 2.0f, 1.0f});
        draw_box_3d(out, b.origin, b.right, b.up, b.forward, {size.x * 0.5f, size.y * 0.5f, size.z * 0.5f}, 1.4f, ui::Color::rgba(0.84f, 0.58f, 0.98f, 0.82f));
        draw_arrow_3d(out, b.origin, b.origin + b.forward * (size.z * 0.5f), b.right, b.up, 0.18f, 1.4f, ui::Color::rgba(0.84f, 0.58f, 0.98f, 0.90f));
    }
}

bool ray_plane(V3 origin, V3 dir, V3 p0, V3 normal, V3& hit) noexcept {
    const float denom = dot(dir, normal);
    if (std::fabs(denom) < 1e-5f) return false;
    const float t = dot(p0 - origin, normal) / denom;
    if (t <= 0.0f) return false;
    hit = origin + dir * t;
    return true;
}

float ray_axis(V3 origin, V3 dir, V3 o, V3 axis) noexcept {
    const V3 w = o - origin;
    const float b = dot(axis, dir), d = dot(axis, w), e = dot(dir, w), denom = 1.0f - b * b;
    if (std::fabs(denom) < 1e-6f) return 0.0f;
    return (b * e - d) / denom;
}

bool compute_light_handle_edit(const Camera& cam, float width, float height, float sx, float sy,
                               LightGizmoHandle handle, const LightData& start_light, const FrameBasis& b,
                               std::string& field_out, double& value_out) noexcept {
    float eo[3], ed[3];
    view_ray(cam, width, height, sx, sy, eo, ed);
    const V3 ro{eo[0], eo[1], eo[2]}, rd{ed[0], ed[1], ed[2]};

    auto axis_for = [&](LightGizmoHandle h) -> V3 {
        switch (h) {
            case LightGizmoHandle::PointRangePosX: case LightGizmoHandle::SpotAnglePosX: case LightGizmoHandle::SpotInnerPosX: return b.right;
            case LightGizmoHandle::PointRangeNegX: case LightGizmoHandle::SpotAngleNegX: return b.right * -1.0f;
            case LightGizmoHandle::PointRangePosY: case LightGizmoHandle::SpotAnglePosY: case LightGizmoHandle::SpotInnerPosY: return b.up;
            case LightGizmoHandle::PointRangeNegY: case LightGizmoHandle::SpotAngleNegY: return b.up * -1.0f;
            case LightGizmoHandle::PointRangePosZ: case LightGizmoHandle::SpotRange: return b.forward;
            case LightGizmoHandle::PointRangeNegZ: return b.forward * -1.0f;
            case LightGizmoHandle::None: break;
        }
        return b.forward;
    };

    switch (handle) {
        case LightGizmoHandle::PointRangePosX:
        case LightGizmoHandle::PointRangeNegX:
        case LightGizmoHandle::PointRangePosY:
        case LightGizmoHandle::PointRangeNegY:
        case LightGizmoHandle::PointRangePosZ:
        case LightGizmoHandle::PointRangeNegZ:
        case LightGizmoHandle::SpotRange: {
            const float t = ray_axis(ro, rd, b.origin, axis_for(handle));
            field_out = "range";
            value_out = static_cast<double>(std::clamp(std::max(0.05f, t), 0.05f, 10000.0f));
            return true;
        }
        case LightGizmoHandle::SpotAnglePosX:
        case LightGizmoHandle::SpotAngleNegX:
        case LightGizmoHandle::SpotAnglePosY:
        case LightGizmoHandle::SpotAngleNegY: {
            const V3 radial_axis = axis_for(handle);
            const V3 plane_n = normalize(cross(b.forward, radial_axis), b.up);
            V3 hit;
            if (!ray_plane(ro, rd, b.origin, plane_n, hit)) {
                const V3 fallback_n = normalize(b.origin - ro, b.forward);
                if (!ray_plane(ro, rd, b.origin + b.forward * (start_light.range * std::cos(start_light.spot_angle * kPi / 360.0f)), fallback_n, hit)) return false;
            }
            const V3 rel = hit - b.origin;
            const float along = std::max(0.05f, dot(rel, b.forward));
            const float radial = std::max(0.01f, std::fabs(dot(rel, radial_axis)));
            const float deg = std::atan2(radial, along) * (360.0f / kPi);
            field_out = "spot_angle";
            value_out = static_cast<double>(std::clamp(deg, 1.0f, 179.0f));
            return true;
        }
        case LightGizmoHandle::SpotInnerPosX:
        case LightGizmoHandle::SpotInnerPosY: {
            const V3 radial_axis = axis_for(handle);
            const V3 plane_n = normalize(cross(b.forward, radial_axis), b.up);
            V3 hit;
            if (!ray_plane(ro, rd, b.origin, plane_n, hit)) return false;
            const V3 rel = hit - b.origin;
            const float along = std::max(0.05f, dot(rel, b.forward));
            const float radial = std::max(0.0f, dot(rel, radial_axis));
            const float half_outer = std::max(0.005f, start_light.spot_angle * kPi / 360.0f);
            const float half_inner = std::clamp(std::atan2(radial, along), 0.0f, half_outer);
            field_out = "spot_blend";
            value_out = static_cast<double>(std::clamp(1.0f - half_inner / half_outer, 0.0f, 1.0f));
            return true;
        }
        case LightGizmoHandle::None:
            break;
    }
    return false;
}

bool parse_handle_name(std::string_view name, LightGizmoHandle& out) noexcept {
    constexpr LightGizmoHandle kAll[] = {
        LightGizmoHandle::PointRangePosX, LightGizmoHandle::PointRangeNegX,
        LightGizmoHandle::PointRangePosY, LightGizmoHandle::PointRangeNegY,
        LightGizmoHandle::PointRangePosZ, LightGizmoHandle::PointRangeNegZ,
        LightGizmoHandle::SpotRange,
        LightGizmoHandle::SpotAnglePosX, LightGizmoHandle::SpotAngleNegX,
        LightGizmoHandle::SpotAnglePosY, LightGizmoHandle::SpotAngleNegY,
        LightGizmoHandle::SpotInnerPosX, LightGizmoHandle::SpotInnerPosY,
    };
    for (const LightGizmoHandle h : kAll) {
        if (light_gizmo_handle_name(h) == name) {
            out = h;
            return true;
        }
    }
    return false;
}

bool resolve_primary_light(Session& s, scene::LocalId& id_out, LightData& light_out, FrameBasis& basis_out) {
    if (s.playing()) return false;
    const OpenDocument* d = s.active();
    if (d == nullptr || !s.primary().valid()) return false;
    const scene::Document& doc = *d->doc;
    const scene::Entity* ent = doc.find(s.primary());
    if (ent == nullptr || concealed(s, doc, ent->id) || locked(s, doc, ent->id)) return false;
    const auto it = ent->components.find("Light");
    if (it == ent->components.end()) return false;
    id_out = ent->id;
    light_out = parse_light(it->second);
    basis_out = basis_of(document_matrix(s, doc, ent->id));
    return true;
}

// ---- commands -------------------------------------------------------------------------------

CommandResult cmd_gizmo_icons(Session& s, const CommandArgs& a) {
    const Value* e = a.get("enabled");
    if (e != nullptr && e->type() != Type::Bool) return CommandResult::fail("enabled is true or false");
    const bool next = e != nullptr ? e->as_bool() : !scene_gizmo_icons_visible(s);
    set_scene_gizmo_icons_visible(s, next);
    return CommandResult::success(obj({{"enabled", Value(next)}}));
}

CommandResult cmd_camera_preview(Session& s, const CommandArgs& a) {
    const Value* e = a.get("enabled");
    if (e != nullptr && e->type() != Type::Bool) return CommandResult::fail("enabled is true or false");
    const bool next = e != nullptr ? e->as_bool() : !camera_preview_visible(s);
    set_camera_preview_visible(s, next);
    const scene::LocalId cam = selected_preview_camera(s);
    return CommandResult::success(obj({
        {"enabled", Value(next)},
        {"active", Value(next && cam.valid() && !s.playing())},
        {"camera", Value(cam.valid() ? cam.str() : std::string())},
    }));
}

CommandResult cmd_gizmo_light_pick(Session& s, const CommandArgs& a) {
    const float w = static_cast<float>(a.num("width", 800.0));
    const float h = static_cast<float>(a.num("height", 600.0));
    const float x = static_cast<float>(a.num("x", 0.0));
    const float y = static_cast<float>(a.num("y", 0.0));
    if (w <= 0.0f || h <= 0.0f) return CommandResult::fail("width and height must be positive");
    const LightGizmoHandle picked = pick_light_gizmo_handle(s, ui::Rect{0, 0, w, h}, x, y);
    return CommandResult::success(obj({
        {"handle", Value(std::string(light_gizmo_handle_name(picked)))},
        {"entity", Value(picked != LightGizmoHandle::None ? s.primary().str() : std::string())},
    }));
}

CommandResult cmd_gizmo_light_drag(Session& s, const CommandArgs& a) {
    scene::LocalId id;
    LightData light;
    FrameBasis basis;
    if (!resolve_primary_light(s, id, light, basis)) return CommandResult::fail("select an unlocked Light entity first");
    const float w = static_cast<float>(a.num("width", 800.0));
    const float h = static_cast<float>(a.num("height", 600.0));
    if (w <= 0.0f || h <= 0.0f) return CommandResult::fail("width and height must be positive");
    LightGizmoHandle handle = LightGizmoHandle::None;
    const std::string hname = a.str("handle");
    if (!hname.empty()) {
        if (!parse_handle_name(hname, handle)) return CommandResult::fail("unknown light gizmo handle: " + hname);
        std::vector<HandlePoint> valid_handles;
        collect_light_handles(light, basis, valid_handles);
        if (std::none_of(valid_handles.begin(), valid_handles.end(), [&](const HandlePoint& hp) { return hp.handle == handle; })) {
            return CommandResult::fail("handle " + hname + " does not apply to this light kind");
        }
    } else {
        const float x0 = static_cast<float>(a.num("x0", 0.0));
        const float y0 = static_cast<float>(a.num("y0", 0.0));
        handle = pick_light_gizmo_handle(s, ui::Rect{0, 0, w, h}, x0, y0);
        if (handle == LightGizmoHandle::None) return CommandResult::fail("no light gizmo handle at start point");
    }
    const float x = static_cast<float>(a.num("x", 0.0));
    const float y = static_cast<float>(a.num("y", 0.0));
    const bool merge = a.flag("merge", false);
    std::string field;
    double value = 0.0;
    if (!compute_light_handle_edit(effective_scene_camera(s, w, h), w, h, x, y, handle, light, basis, field, value)) {
        return CommandResult::fail("pointer ray did not intersect handle plane");
    }
    const scene::Result r = s.apply(scene::cmd_set_property(id, "Light", field, Value(value)), merge);
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(obj({
        {"entity", Value(id.str())},
        {"handle", Value(std::string(light_gizmo_handle_name(handle)))},
        {"field", Value(field)},
        {"value", Value(value)},
    }));
}

constexpr CommandParam kToggle[] = {{"enabled", "bool", "true to show, false to hide; omit to toggle", false}};
constexpr CommandParam kLightPick[] = {
    {"x", "number", "viewport x in points", true},
    {"y", "number", "viewport y in points", true},
    {"width", "number", "viewport width in points", false},
    {"height", "number", "viewport height in points", false},
};
constexpr CommandParam kLightDrag[] = {
    {"handle", "string", "handle name (optional when x0 and y0 pick a handle)", false},
    {"x0", "number", "drag start x in viewport points", false},
    {"y0", "number", "drag start y in viewport points", false},
    {"x", "number", "current pointer x in viewport points", true},
    {"y", "number", "current pointer y in viewport points", true},
    {"width", "number", "viewport width in points", false},
    {"height", "number", "viewport height in points", false},
    {"merge", "bool", "merge into the preceding undo step", false},
};

}  // namespace

bool scene_gizmo_icons_visible(const Session& s) {
    return s.component_icons;
}

void set_scene_gizmo_icons_visible(Session& s, bool on) {
    if (s.component_icons == on) return;
    s.component_icons = on;
    s.touch("tool");
}

bool camera_preview_visible(const Session& s) {
    return s.camera_preview;
}

void set_camera_preview_visible(Session& s, bool on) {
    if (s.camera_preview == on) return;
    s.camera_preview = on;
    s.touch("tool");
}

scene::LocalId selected_preview_camera(const Session& s) {
    if (s.playing()) return {};
    const OpenDocument* d = s.active();
    if (d == nullptr || !s.primary().valid()) return {};
    const scene::Document& doc = *d->doc;
    const scene::Entity* ent = doc.find(s.primary());
    if (ent == nullptr || concealed(s, doc, ent->id)) return {};
    return ent->components.contains("Camera") ? ent->id : scene::LocalId{};
}

bool camera_preview_active(const Session& s) {
    return s.overlays && camera_preview_visible(s) && selected_preview_camera(s).valid();
}

bool extract_selected_camera(Session& s, renderer::ExtractedCamera& out, std::uint64_t& key_out) {
    out = renderer::ExtractedCamera{};
    key_out = 0;
    if (!camera_preview_active(s)) return false;
    const OpenDocument* d = s.active();
    if (d == nullptr) return false;
    const scene::Document& doc = *d->doc;
    const scene::LocalId id = selected_preview_camera(s);
    const scene::Entity* ent = doc.find(id);
    if (ent == nullptr) return false;
    const auto ci = ent->components.find("Camera");
    if (ci == ent->components.end()) return false;

    renderer::Camera cam{};
    {
        const schema::ReadScope read("scene");
        if (const schema::Type* st = schema::find_type("Camera"); st != nullptr && st->size == sizeof(renderer::Camera)) {
            std::vector<schema::Issue> issues;
            (void)schema::from_json(*st, ci->second, &cam, issues, scene::scene_ref_codec());
        }
    }
    cam.fov = std::clamp(cam.fov, 1.0f, 179.0f);
    cam.near_plane = std::clamp(cam.near_plane, 0.001f, 1000.0f);
    cam.far_plane = std::max(cam.near_plane + 0.01f, cam.far_plane);
    cam.ortho_size = std::clamp(cam.ortho_size, 0.01f, 10000.0f);
    cam.occlusion_culling = false;

    out.camera = cam;
    out.world = document_matrix(s, doc, id);
    out.valid = true;
    out.entity = ent->stable != 0 ? ent->stable : (static_cast<std::uint64_t>(id.value) + 1u);

    std::uint64_t h = core::fnv1a64("camera-preview");
    h = core::hash_combine(h, static_cast<std::uint64_t>(id.value));
    h = core::hash_combine(h, d->revision);
    h = core::hash_combine(h, s.project_revision());
    h = core::hash_combine(h, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(d->doc.get())));
    for (int i = 0; i < 16; ++i) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &out.world.m[i], 4);
        h = core::hash_combine(h, bits);
    }
    key_out = h;
    return true;
}

ComponentIconKind scene_gizmo_icon_kind(const scene::Entity& entity) {
    if (const auto li = entity.components.find("Light"); li != entity.components.end()) {
        const LightData ld = parse_light(li->second);
        switch (ld.kind) {
            case ParsedLightKind::Directional: return ComponentIconKind::LightDirectional;
            case ParsedLightKind::Point: return ComponentIconKind::LightPoint;
            case ParsedLightKind::Spot: return ComponentIconKind::LightSpot;
        }
    }
    if (entity.components.contains("Camera")) return ComponentIconKind::Camera;
    if (entity.components.contains("AudioSource") || entity.components.contains("AudioListener")) return ComponentIconKind::Audio;
    if (entity.components.contains("ReflectionProbe")) return ComponentIconKind::ReflectionProbe;
    if (entity.components.contains("DecalProjector")) return ComponentIconKind::DecalProjector;
    if (entity.components.contains("ParticleSystem") || entity.components.contains("VfxEmitter") ||
        entity.components.contains("WindZone") || entity.components.contains("WeatherZone") || entity.components.contains("MistSource")) {
        return ComponentIconKind::Effect;
    }
    return ComponentIconKind::None;
}

std::string_view light_gizmo_handle_name(LightGizmoHandle handle) noexcept {
    switch (handle) {
        case LightGizmoHandle::None: return "none";
        case LightGizmoHandle::PointRangePosX: return "point-range+x";
        case LightGizmoHandle::PointRangeNegX: return "point-range-x";
        case LightGizmoHandle::PointRangePosY: return "point-range+y";
        case LightGizmoHandle::PointRangeNegY: return "point-range-y";
        case LightGizmoHandle::PointRangePosZ: return "point-range+z";
        case LightGizmoHandle::PointRangeNegZ: return "point-range-z";
        case LightGizmoHandle::SpotRange: return "spot-range";
        case LightGizmoHandle::SpotAnglePosX: return "spot-angle+x";
        case LightGizmoHandle::SpotAngleNegX: return "spot-angle-x";
        case LightGizmoHandle::SpotAnglePosY: return "spot-angle+y";
        case LightGizmoHandle::SpotAngleNegY: return "spot-angle-y";
        case LightGizmoHandle::SpotInnerPosX: return "spot-inner+x";
        case LightGizmoHandle::SpotInnerPosY: return "spot-inner+y";
    }
    return "none";
}

namespace {
const std::vector<IconEntity>& icon_entities(Session& s, const scene::Document& doc) {
    SceneGizmosState& st = gizmos_state(s);
    const OpenDocument* d = s.active();
    const bool kept = !s.playing() && d != nullptr && d->doc.get() == &doc;
    if (kept && st.icon_doc == &doc && st.icon_revision == d->revision && st.icon_project == s.project_revision()) return st.icons;
    st.icons.clear();
    st.sky_id = {};
    st.sun_id = {};
    st.sky = {};
    std::uint64_t environment_sun = 0;
    st.icon_doc = kept ? &doc : nullptr;
    st.icon_revision = kept ? d->revision : 0;
    st.icon_project = s.project_revision();
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* ent = doc.find(id);
        if (ent == nullptr) continue;
        if (!st.sky_id.valid() && ent->components.contains("Sky")) {
            st.sky_id = id;
            std::vector<schema::Issue> issues;
            (void)schema::from_json(*schema::find_type("Sky"), ent->components.at("Sky"), &st.sky, issues, scene::scene_ref_codec());
        }
        if (const auto env = ent->components.find("Environment"); env != ent->components.end()) {
            if (const Value* sun = env->second.find("sun"); sun != nullptr && sun->type() == Type::String && !scene::parse_stable_ref(sun->as_string(), environment_sun))
                environment_sun = scene::LocalId::parse(sun->as_string()).value;
        }
        const ComponentIconKind kind = scene_gizmo_icon_kind(*ent);
        if (kind == ComponentIconKind::None) continue;
        const auto li = ent->components.find("Light");
        st.icons.push_back({id, kind, li != ent->components.end() ? light_tint(parse_light(li->second).color) : ui::Color::rgba(1.0f, 0.96f, 0.86f, 1.0f)});
    }
    if (st.sky.sun_by_location) {
        float brightest = -1;
        scene::LocalId fallback{}, strongest{};
        for (const auto& icon : st.icons) {
            if (icon.kind != ComponentIconKind::LightDirectional) continue;
            const auto& light = *doc.find(icon.id);
            if (st.sky.sun.id == icon.id.value || (light.stable != 0 && st.sky.sun.id == light.stable)) {
                st.sun_id = icon.id;
                break;
            }
            if (environment_sun == icon.id.value || (light.stable != 0 && environment_sun == light.stable)) fallback = icon.id;
            const float lux = json_float(light.components.at("Light"), "intensity", 800);
            if (lux > brightest) { brightest = lux; strongest = icon.id; }
        }
        if (!st.sun_id.valid()) st.sun_id = fallback.valid() ? fallback : strongest;
    }
    return st.icons;
}
}  // namespace

void record_components(GizmoRecorder& r, bool wires, const Camera& camera) {
    auto& s = r.s;
    const auto& doc = r.doc;
    if (!wires) {
        for (const auto& [id, kind, tint] : icon_entities(s, doc)) {
            const auto* e = doc.find(id);
            if (!e || concealed(s, doc, id)) continue;
            for (const char* type : {"Light", "Camera", "AudioSource", "AudioListener", "ReflectionProbe", "DecalProjector", "ParticleSystem", "VfxEmitter", "WindZone", "WeatherZone", "MistSource"}) {
                if (!e->components.contains(type)) continue;
                float at[3];
                entity_position(s, doc, id, at);
                r.begin(id, type);
                r.add(GizmoKind::Icon, {at[0],at[1],at[2]}, {}, {}, kIconBadgeRadius*2, tint, static_cast<std::uint32_t>(kind));
                break;
            }
        }
        return;
    }
    if (s.selection().empty()) return;
    (void)icon_entities(s, doc);
    const auto& state = gizmos_state(s);
    const auto* sky = state.sky.sun_by_location ? &state.sky : nullptr;
    for (const auto id : s.selection()) {
        const auto* ent = doc.find(id);
        if (!ent || concealed(s, doc, id)) continue;
        if (const auto it = ent->components.find("Light"); it != ent->components.end()) {
            r.begin(id, "Light");
            paint_light_gizmo(s, r, camera, id, doc, it->second, id == state.sun_id ? sky : nullptr);
        }
        if (sky && id == state.sky_id && !r.selection.contains(state.sun_id.value)) {
            r.begin(id, "Sky");
            if (const auto* sun = doc.find(state.sun_id)) {
                if (!concealed(s, doc, sun->id)) paint_light_gizmo(s, r, camera, sun->id, doc, sun->components.at("Light"), sky);
            } else {
                draw_sun_compass(r, *sky, basis_of(document_matrix(s, doc, id)).origin, 1);
            }
        }
        if (const auto it = ent->components.find("Camera"); it != ent->components.end()) {
            if (!(s.camera.mode_2d && ent->components.contains("Camera2D"))) {
                r.begin(id, "Camera");
                paint_camera_gizmo(s, r, id, doc, it->second);
            }
        }
        paint_probe_or_decal_gizmo(s, r, id, doc, *ent);
    }
}

void paint_component_badge(ui::DrawList& out, const GizmoPrimitive& icon, float x, float y, bool selected) {
    draw_component_icon(out, static_cast<ComponentIconKind>(icon.first), x, y, selected, gizmo_color(icon.rgba));
}

void paint_light_controls(Session& s, ui::DrawList& out, const ui::Rect& rect) {
    scene::LocalId id;
    LightData light;
    FrameBasis b;
    if (!s.overlays || !resolve_primary_light(s, id, light, b)) return;
    const ScreenProjector pr(rect, effective_scene_camera(s, rect.width, rect.height));
    const auto base = light_tint(light.color);
    SceneGizmosState& st = gizmos_state(s);
    std::vector<HandlePoint> handles;
    collect_light_handles(light, b, handles);
    for (const HandlePoint& hp : handles) {
        float sx, sy, depth;
        if (!pr.project(hp.world, sx, sy, depth)) continue;
        const bool lit = (st.active != LightGizmoHandle::None ? st.active : st.hot) == hp.handle;
        draw_handle_diamond(out, sx, sy, lit, base);
    }
}

void paint_scene_gizmos(Session& s, ui::DrawList& out, const ui::Rect& rect) {
    std::vector<PlacedLabel> labels;
    paint_gizmo_batches(s, out, rect, false, labels);
}

LightGizmoHandle pick_light_gizmo_handle(Session& s, const ui::Rect& rect, float x, float y) {
    if (!s.overlays || rect.width <= 1.0f || rect.height <= 1.0f) return LightGizmoHandle::None;
    scene::LocalId id;
    LightData light;
    FrameBasis basis;
    if (!resolve_primary_light(s, id, light, basis)) return LightGizmoHandle::None;

    const ScreenProjector pr(rect, effective_scene_camera(s, rect.width, rect.height));
    std::vector<HandlePoint> handles;
    collect_light_handles(light, basis, handles);
    LightGizmoHandle best = LightGizmoHandle::None;
    float best_dist2 = kHandlePickRadius * kHandlePickRadius;
    for (const HandlePoint& hp : handles) {
        float sx, sy, depth;
        if (!pr.project(hp.world, sx, sy, depth)) continue;
        const float dx = sx - x, dy = sy - y;
        const float d2 = dx * dx + dy * dy;
        if (d2 <= best_dist2) {
            best_dist2 = d2;
            best = hp.handle;
        }
    }
    return best;
}

bool scene_gizmo_pointer_down(Session& s, const ui::Rect& rect, float x, float y) {
    const LightGizmoHandle picked = pick_light_gizmo_handle(s, rect, x, y);
    if (picked == LightGizmoHandle::None) return false;
    scene::LocalId id;
    LightData light;
    FrameBasis basis;
    if (!resolve_primary_light(s, id, light, basis)) return false;
    SceneGizmosState& st = gizmos_state(s);
    st.active = picked;
    st.hot = picked;
    st.drag_entity = id;
    st.drag_started = true;
    st.drag_wrote = false;
    st.down_x = x;
    st.down_y = y;
    st.start_light = light;
    st.start_basis = basis;
    return true;
}

bool scene_gizmo_pointer_drag(Session& s, const ui::Rect& rect, float x, float y) {
    SceneGizmosState& st = gizmos_state(s);
    if (!st.drag_started || st.active == LightGizmoHandle::None || !st.drag_entity.valid()) return false;
    std::string field;
    double value = 0.0;
    if (!compute_light_handle_edit(effective_scene_camera(s, rect.width, rect.height), rect.width, rect.height, x - rect.x, y - rect.y,
                                   st.active, st.start_light, st.start_basis, field, value)) {
        return true;
    }
    const bool merge = st.drag_wrote;
    const CommandResult r = s.run("property.set", obj({{"id", Value(st.drag_entity.str())}, {"type", Value("Light")}, {"field", Value(field)}, {"value", Value(value)}, {"merge", Value(merge)}}));
    if (r.ok) st.drag_wrote = true;
    return true;
}

bool scene_gizmo_pointer_up(Session& s) {
    SceneGizmosState& st = gizmos_state(s);
    if (!st.drag_started) return false;
    st.drag_started = false;
    st.drag_wrote = false;
    st.active = LightGizmoHandle::None;
    st.drag_entity = {};
    return true;
}

bool scene_gizmo_dragging(Session& s) {
    return gizmos_state(s).drag_started;
}

bool scene_gizmo_hover(Session& s, const ui::Rect& rect, float x, float y, bool free) {
    SceneGizmosState& st = gizmos_state(s);
    const LightGizmoHandle next = free ? pick_light_gizmo_handle(s, rect, x, y) : LightGizmoHandle::None;
    if (next == st.hot) return false;
    st.hot = next;
    return true;
}

void build_camera_preview_overlay(Session& s, ui::Element& stage) {
    if (!camera_preview_active(s)) return;
    const OpenDocument* d = s.active();
    if (d == nullptr) return;
    const scene::LocalId cam_id = selected_preview_camera(s);
    const scene::Entity* ent = d->doc->find(cam_id);
    if (ent == nullptr) return;

    std::string subtitle;
    if (const auto ci = ent->components.find("Camera"); ci != ent->components.end()) {
        char buf[32];
        if (json_bool(ci->second, "orthographic", false)) {
            std::snprintf(buf, sizeof buf, "Ortho %.1f", static_cast<double>(json_float(ci->second, "ortho_size", 5.0f)));
        } else {
            std::snprintf(buf, sizeof buf, "%.0f deg", static_cast<double>(json_float(ci->second, "fov", 60.0f)));
        }
        subtitle = buf;
    }

    ui::Element& card = add_child(stage, "VisualElement", "viewport-camera-preview", "jage-cam-preview");
    card.set_picking(true);

    ui::Element& head = add_child(card, "VisualElement", "viewport-camera-preview-head", "jage-cam-preview__head");
    const std::string title = ent->name.empty() ? std::string("Camera") : ent->name;
    add_child(head, "Label", "viewport-camera-preview-title", "jage-cam-preview__title", title);
    if (!subtitle.empty()) {
        add_child(head, "Label", "viewport-camera-preview-meta", "jage-meta", subtitle);
    }
    ui::Element& close = add_icon_button(head, "viewport-camera-preview-close", Icon::Close, command_tooltip("camera.preview"), "jage-btn--ghost");
    close.on_click = [&s](ui::Element&) { (void)s.run("camera.preview", obj({{"enabled", Value(false)}})); };

    ui::Element& frame = add_child(card, "Canvas", "viewport-camera-preview-canvas", "jage-cam-preview__frame");
    frame.set_picking(false);
    frame.on_paint = [&s](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        out.rect(r, ui::Color::rgba(0.08f, 0.10f, 0.12f, 1.0f));
        SceneView& view = scene_view(s);
        out.push_clip(r);
        if (view.available()) {
            out.image(r, ui::TextureRef{kCameraPreviewImageKey, view.camera_preview_width(), view.camera_preview_height()}, ui::Color::rgba(1, 1, 1, 1));
        } else {
            // Headless fallback grid when no GPU device backs the Scene view.
            const ui::Color grid = ui::Color::rgba(0.24f, 0.27f, 0.31f, 0.75f);
            out.line(r.x, r.y + r.height * 0.5f, r.x + r.width, r.y + r.height * 0.5f, 1.0f, grid);
            out.line(r.x + r.width * 0.5f, r.y, r.x + r.width * 0.5f, r.y + r.height, 1.0f, grid);
        }
        out.pop_clip();
    };

    ui::Element& actions = add_child(card, "VisualElement", "viewport-camera-preview-actions", "jage-cam-preview__actions");
    ui::Element& align_cam = add_child(actions, "Button", "camera-align-with-view", "jage-cam-preview__btn", "Align to View");
    align_cam.set_attribute("tooltip", command_tooltip("transform.align_to_view"));
    align_cam.on_click = [&s](ui::Element&) { (void)s.run("transform.align_to_view"); };

    ui::Element& align_view = add_child(actions, "Button", "camera-align-view-to-selected", "jage-cam-preview__btn", "View to Selection");
    align_view.set_attribute("tooltip", command_tooltip("view.to_selection"));
    align_view.on_click = [&s](ui::Element&) { (void)s.run("view.to_selection"); };
}

JAGE_EDITOR_COMMAND("gizmo.icons", "Scene Component Icons", "View", "", "toggles or sets the Scene view component icons for lights, cameras, audio sources, probes and decals", kToggle, &cmd_gizmo_icons, false, false, false, None);
JAGE_EDITOR_COMMAND("gizmo.light.pick", "Pick Light Gizmo Handle", "View", "", "returns the selected light gizmo handle under a Scene view point in points", kLightPick, &cmd_gizmo_light_pick, true, true, false, None);
JAGE_EDITOR_COMMAND("gizmo.light.drag", "Drag Light Gizmo Handle", "View", "", "drags a selected light gizmo handle (range, spot_angle or spot_blend) in one undo step", kLightDrag, &cmd_gizmo_light_drag, true, true, true, None);
JAGE_EDITOR_COMMAND("camera.preview", "Camera Preview", "View", "", "toggles or sets the live picture-in-picture preview shown in the Scene view when a Camera is selected", kToggle, &cmd_camera_preview, false, false, false, None);

}  // namespace jage::editor
