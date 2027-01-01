// The editor's vector icons: stroke drawings on a 16-unit grid, one voice for every toolbar, tab and row.
#include "jage/editor/icons.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/panels.hpp"

namespace jage::editor {
namespace {
constexpr Icon kIcons[] = {
    Icon::Play, Icon::Pause, Icon::Step, Icon::Hand, Icon::Select, Icon::Move, Icon::Rotate, Icon::Scale, Icon::Pivot, Icon::Center, Icon::Global, Icon::Local, Icon::Focus,
    Icon::Undo, Icon::Redo, Icon::Save, Icon::Layout, Icon::Plus, Icon::Close, Icon::Undock, Icon::ChevronRight, Icon::ChevronDown, Icon::Search, Icon::Eye, Icon::EyeOff,
    Icon::Entity, Icon::Prefab, Icon::Folder, Icon::Trash, Icon::Refresh, Icon::CsgCombine, Icon::CsgAdd, Icon::CsgSubtract, Icon::CsgIntersect, Icon::Rect, Icon::Transform, Icon::Snap, Icon::Help, Icon::Annotate, Icon::Terrain, Icon::Lock, Icon::Unlock, Icon::Arrow, Icon::Freehand, Icon::Surface, Icon::Align, Icon::WorldGrid, Icon::Scene, Icon::More, Icon::ChevronUp, Icon::List, Icon::Grid, Icon::Spline, Icon::Camera, Icon::PlayFromView, Icon::Brush, Icon::Trees, Icon::StepBack, Icon::ChangeBack, Icon::ChangeForward,
    Icon::Line, Icon::Fill, Icon::Eraser, Icon::Eyedropper, Icon::TurnLeft, Icon::TurnRight, Icon::MirrorX, Icon::MirrorY,
};
constexpr std::string_view kNames[] = {
    "play", "pause", "step", "hand", "select", "move", "rotate", "scale", "pivot", "center", "global", "local", "focus",
    "undo", "redo", "save", "layout", "plus", "close", "undock", "chevron-right", "chevron-down", "search", "eye", "eye-off",
    "entity", "prefab", "folder", "trash", "refresh", "csg-combine", "csg-add", "csg-subtract", "csg-intersect", "rect", "transform", "snap", "help", "annotate", "terrain", "lock", "unlock", "arrow", "freehand", "surface", "align", "world-grid", "scene", "more", "chevron-up", "list", "grid", "spline", "camera", "play-from-view", "brush", "trees", "step-back", "change-back", "change-forward",
    "line", "fill", "eraser", "eyedropper", "turn-left", "turn-right", "mirror-x", "mirror-y",
};
static_assert(std::size(kIcons) == std::size(kNames));
constexpr float kPi = 3.14159265f;

// Maps grid units (0..16) into the target square.
struct Pen {
    ui::DrawList& out;
    float ox, oy, k, width;
    ui::Color c;
    [[nodiscard]] float x(float gx) const { return ox + gx * k; }
    [[nodiscard]] float y(float gy) const { return oy + gy * k; }
    void line(float x0, float y0, float x1, float y1) const { out.line(x(x0), y(y0), x(x1), y(y1), width, c); }
    void path(std::initializer_list<float> pts, bool closed = false) const { std::vector<float> p; p.reserve(pts.size()); bool even = true; for (const float v : pts) { p.push_back(even ? x(v) : y(v)); even = !even; } out.polyline(p, width, c, closed); }
    void fill(std::initializer_list<float> pts) const { std::vector<float> p; p.reserve(pts.size()); bool even = true; for (const float v : pts) { p.push_back(even ? x(v) : y(v)); even = !even; } out.polygon(p, c); }
    // an arc from a0 to a1 degrees, clockwise on screen (0 points right, 90 down)
    void arc(float cx, float cy, float rx, float ry, float a0, float a1, bool closed = false) const {
        std::vector<float> p;
        const int n = std::max(6, static_cast<int>(std::fabs(a1 - a0) / 12));
        for (int i = 0; i <= n; ++i) { const float a = (a0 + (a1 - a0) * static_cast<float>(i) / static_cast<float>(n)) * kPi / 180; p.push_back(x(cx + rx * std::cos(a))); p.push_back(y(cy + ry * std::sin(a))); }
        out.polyline(p, width, c, closed);
    }
    void disc(float cx, float cy, float r) const { std::vector<float> p; for (int i = 0; i < 16; ++i) { const float a = static_cast<float>(i) * kPi / 8; p.push_back(x(cx + r * std::cos(a))); p.push_back(y(cy + r * std::sin(a))); } out.polygon(p, c); }
    void rect(float rx, float ry, float rw, float rh) const { path({rx, ry, rx + rw, ry, rx + rw, ry + rh, rx, ry + rh}, true); }
    // an arrowhead at (tx, ty) pointing along degrees `a`
    void head(float tx, float ty, float a, float len = 2.6f) const {
        const float r = a * kPi / 180;
        for (const float side : {-1.0f, 1.0f}) { const float b = r + kPi + side * 0.75f; line(tx, ty, tx + len * std::cos(b), ty + len * std::sin(b)); }
    }
    void cube(bool filled_top) const {
        path({8, 2, 14, 5, 14, 11, 8, 14, 2, 11, 2, 5}, true);
        line(2, 5, 8, 8); line(14, 5, 8, 8); line(8, 8, 8, 14);
        if (filled_top) fill({8, 2, 14, 5, 8, 8, 2, 5});
    }
    void undo_shape(bool mirror) const {
        const auto m = [mirror](float v) { return mirror ? 16 - v : v; };
        line(m(3.5f), 6, m(10), 6);
        head(m(3.5f), 6, mirror ? 0.0f : 180.0f);
        if (!mirror) arc(10, 9.25f, 3.25f, 3.25f, -90, 90); else arc(6, 9.25f, 3.25f, 3.25f, 270, 90);
        line(m(10), 12.5f, m(6), 12.5f);
    }
};
}  // namespace

std::span<const Icon> all_icons() noexcept { return kIcons; }
std::string_view icon_name(Icon icon) noexcept { const auto i = static_cast<std::size_t>(icon); return i < std::size(kNames) ? kNames[i] : std::string_view{}; }

void draw_icon(ui::DrawList& out, Icon icon, const ui::Rect& r, const ui::Color& color, float size) {
    const float s = std::max(1.0f, size);
    if (out.clips_out(ui::Rect{r.x + (r.width - s) / 2 - s, r.y + (r.height - s) / 2 - s, 3 * s, 3 * s})) return;  // strokes stay within one icon size around it
    const Pen p{out, r.x + (r.width - s) / 2, r.y + (r.height - s) / 2, s / 16, std::max(1.0f, 1.5f * s / 16), color};
    switch (icon) {
        case Icon::Play: p.fill({4.5f, 2.5f, 13, 8, 4.5f, 13.5f}); break;
        case Icon::PlayFromView: p.fill({7, 5.5f, 13.5f, 9.5f, 7, 13.5f}); p.path({2, 6, 2, 2, 6, 2}); p.path({10, 2, 14, 2, 14, 5}); p.path({2, 10, 2, 14, 5, 14}); break;
        case Icon::Pause: p.fill({4, 3, 6.5f, 3, 6.5f, 13, 4, 13}); p.fill({9.5f, 3, 12, 3, 12, 13, 9.5f, 13}); break;
        case Icon::Step: p.fill({3, 3, 10, 8, 3, 13}); p.fill({11, 3, 13, 3, 13, 13, 11, 13}); break;
        case Icon::StepBack: p.fill({13, 3, 6, 8, 13, 13}); p.fill({3, 3, 5, 3, 5, 13, 3, 13}); break;
        // a time line's mark with the way to it
        case Icon::ChangeBack: p.fill({4.5f, 4, 8.5f, 8, 4.5f, 12, 0.5f, 8}); p.fill({15, 3.5f, 9.5f, 8, 15, 12.5f}); break;
        case Icon::ChangeForward: p.fill({11.5f, 4, 15.5f, 8, 11.5f, 12, 7.5f, 8}); p.fill({1, 3.5f, 6.5f, 8, 1, 12.5f}); break;
        case Icon::Hand:
            for (const float fx : {5.0f, 7.33f, 9.66f}) p.line(fx, 3.5f, fx, 8.5f);
            p.line(12, 5, 12, 9.5f);
            p.path({12, 9.5f, 12, 11, 10.5f, 14, 6.5f, 14, 3, 9.5f, 3.6f, 8.6f, 5, 9.3f});
            p.line(5, 8.5f, 5, 9.3f);
            break;
        case Icon::Select: p.path({4, 2, 4, 13, 6.8f, 10.4f, 8.8f, 14.2f, 10.6f, 13.3f, 8.7f, 9.6f, 12.5f, 9.6f}, true); break;
        case Icon::Move:
            p.line(8, 2, 8, 14); p.line(2, 8, 14, 8);
            p.head(8, 2, -90); p.head(8, 14, 90); p.head(2, 8, 180); p.head(14, 8, 0);
            break;
        case Icon::Rotate: p.arc(8, 8, 5.5f, 5.5f, -60, 230); p.head(8 + 5.5f * std::cos(230 * kPi / 180), 8 + 5.5f * std::sin(230 * kPi / 180), 320); break;
        case Icon::Scale: p.rect(2.5f, 6.5f, 7, 7); p.line(7, 9, 13.5f, 2.5f); p.line(9.5f, 2.5f, 13.5f, 2.5f); p.line(13.5f, 2.5f, 13.5f, 6.5f); break;
        case Icon::Rect: p.rect(3, 4, 10, 8); p.disc(3, 4, 1.4f); p.disc(13, 4, 1.4f); p.disc(3, 12, 1.4f); p.disc(13, 12, 1.4f); break;
        case Icon::Transform: p.arc(8, 8, 5.5f, 5.5f, 0, 360, true); p.line(8, 4, 8, 12); p.line(4, 8, 12, 8); p.head(8, 4, -90); p.head(12, 8, 0); break;
        case Icon::Snap: p.arc(8, 8, 4.5f, 4.5f, 0, 180); p.line(3.5f, 8, 3.5f, 3); p.line(12.5f, 8, 12.5f, 3); p.line(2, 5, 5, 5); p.line(11, 5, 14, 5); break;
        case Icon::Pivot: p.rect(2.5f, 2.5f, 11, 11); p.disc(4.5f, 11.5f, 2.2f); break;
        case Icon::Center: p.rect(2.5f, 2.5f, 11, 11); p.disc(8, 8, 2.2f); break;
        case Icon::Global: p.arc(8, 8, 6, 6, 0, 360, true); p.arc(8, 8, 2.6f, 6, 0, 360, true); p.line(2, 8, 14, 8); break;
        case Icon::Local: case Icon::Entity: p.cube(false); break;
        case Icon::Prefab: p.cube(true); break;
        case Icon::Focus:
            p.path({2.5f, 6, 2.5f, 2.5f, 6, 2.5f}); p.path({10, 2.5f, 13.5f, 2.5f, 13.5f, 6}); p.path({13.5f, 10, 13.5f, 13.5f, 10, 13.5f}); p.path({6, 13.5f, 2.5f, 13.5f, 2.5f, 10});
            p.disc(8, 8, 1.8f);
            break;
        case Icon::Undo: p.undo_shape(false); break;
        case Icon::Redo: p.undo_shape(true); break;
        case Icon::Save: p.path({2.5f, 2.5f, 11, 2.5f, 13.5f, 5, 13.5f, 13.5f, 2.5f, 13.5f}, true); p.path({5, 2.5f, 5, 6, 10, 6, 10, 2.5f}); p.rect(5, 9.5f, 6, 4); break;
        case Icon::Layout: p.rect(2, 3, 12, 10); p.line(6, 3, 6, 13); p.line(6, 9, 14, 9); break;
        case Icon::Plus: p.line(8, 3, 8, 13); p.line(3, 8, 13, 8); break;
        case Icon::Close: p.line(4, 4, 12, 12); p.line(12, 4, 4, 12); break;
        case Icon::Undock: p.path({7, 4.5f, 2.5f, 4.5f, 2.5f, 13.5f, 11.5f, 13.5f, 11.5f, 9}); p.line(7.5f, 8.5f, 13.5f, 2.5f); p.line(9.5f, 2.5f, 13.5f, 2.5f); p.line(13.5f, 2.5f, 13.5f, 6.5f); break;
        case Icon::ChevronRight: p.path({6, 3.5f, 10.5f, 8, 6, 12.5f}); break;
        case Icon::ChevronDown: p.path({3.5f, 6, 8, 10.5f, 12.5f, 6}); break;
        case Icon::Search: p.arc(7, 7, 4.5f, 4.5f, 0, 360, true); p.line(10.3f, 10.3f, 14, 14); break;
        case Icon::Eye: p.arc(8, 11.28f, 7.28f, 7.28f, 206.8f, 333.2f); p.arc(8, 4.72f, 7.28f, 7.28f, 26.8f, 153.2f); p.disc(8, 8, 2); break;
        case Icon::EyeOff: p.arc(8, 11.28f, 7.28f, 7.28f, 206.8f, 333.2f); p.arc(8, 4.72f, 7.28f, 7.28f, 26.8f, 153.2f); p.line(2.5f, 13.5f, 13.5f, 2.5f); break;
        case Icon::Lock: p.rect(3.5f, 7, 9, 7); p.arc(8, 7, 2.75f, 4, 180, 360); break;
        case Icon::Unlock: p.rect(3.5f, 7, 9, 7); p.path({5.25f, 7, 5.25f, 5}); p.arc(8, 5, 2.75f, 3, 180, 330); break;
        case Icon::Surface: p.rect(5, 2.5f, 6, 6); p.path({1.5f, 12, 5, 9.5f, 11, 9.5f, 14.5f, 13}); break;
        case Icon::WorldGrid: p.line(2, 5.5f, 14, 5.5f); p.line(2, 10.5f, 14, 10.5f); p.line(5.5f, 2, 5.5f, 14); p.line(10.5f, 2, 10.5f, 14); break;
        case Icon::Align: p.line(2, 13.5f, 14, 7.5f); p.line(8, 10.5f, 5, 4.5f); p.head(5, 4.5f, 243); break;
        case Icon::Scene: p.rect(2, 3, 12, 10); p.path({2, 11, 6, 7, 9, 10, 11, 8, 14, 11}); p.disc(10.5f, 5.8f, 1.1f); break;
        case Icon::More: p.disc(8, 3.5f, 1.2f); p.disc(8, 8, 1.2f); p.disc(8, 12.5f, 1.2f); break;
        case Icon::Folder: p.path({2, 3.5f, 6, 3.5f, 7.5f, 5.5f, 14, 5.5f, 14, 13, 2, 13}, true); break;
        case Icon::Trash: p.line(2.5f, 4, 13.5f, 4); p.path({6, 4, 6, 2.5f, 10, 2.5f, 10, 4}); p.path({4, 4, 5, 14, 11, 14, 12, 4}); p.line(7, 6.5f, 7, 11.5f); p.line(9, 6.5f, 9, 11.5f); break;
        case Icon::Refresh: p.arc(8, 8, 5.5f, 5.5f, -40, 250); p.head(8 + 5.5f * std::cos(250 * kPi / 180), 8 + 5.5f * std::sin(250 * kPi / 180), 340); break;
        case Icon::CsgCombine: p.rect(2.5f, 5.5f, 8, 8); p.rect(5.5f, 2.5f, 8, 8); break;
        case Icon::CsgAdd: p.rect(2.5f, 2.5f, 11, 11); p.line(8, 5, 8, 11); p.line(5, 8, 11, 8); break;
        case Icon::CsgSubtract: p.rect(2.5f, 2.5f, 11, 11); p.line(5, 8, 11, 8); break;
        case Icon::Help:
            p.arc(8, 8, 6.5f, 6.5f, 0, 360, true);
            p.arc(8, 6.4f, 2.1f, 2.1f, 180, 405);
            p.line(8 + 2.1f * std::cos(45 * kPi / 180), 6.4f + 2.1f * std::sin(45 * kPi / 180), 8, 9.4f);
            p.disc(8, 11.6f, 0.9f);
            break;
        case Icon::CsgIntersect: p.arc(6, 8, 4.5f, 4.5f, 0, 360, true); p.arc(10, 8, 4.5f, 4.5f, 0, 360, true); p.fill({8, 4.6f, 9.6f, 8, 8, 11.4f, 6.4f, 8}); break;
        case Icon::ChevronUp: p.path({3.5f, 10, 8, 5.5f, 12.5f, 10}); break;
        case Icon::List: for (const float y : {4.0f, 8.0f, 12.0f}) { p.line(2.5f, y, 3.5f, y); p.line(6, y, 13.5f, y); } break;
        case Icon::Grid: for (const float gx : {2.5f, 9.0f}) for (const float gy : {2.5f, 9.0f}) p.rect(gx, gy, 4.5f, 4.5f); break;
        case Icon::Camera: p.rect(2, 5, 12, 8.5f); p.line(5.5f, 5, 6.5f, 3); p.line(6.5f, 3, 9.5f, 3); p.line(9.5f, 3, 10.5f, 5); p.arc(8, 9.25f, 2.5f, 2.5f, 0, 360, true); break;
        case Icon::Arrow: p.line(3, 13, 12.5f, 3.5f); p.line(6.5f, 3.5f, 12.5f, 3.5f); p.line(12.5f, 3.5f, 12.5f, 9.5f); break;
        case Icon::Freehand: p.path({2, 12, 3.5f, 6.5f, 5.5f, 4.5f, 7, 6.5f, 7, 10, 8.5f, 11.5f, 10.5f, 10, 12, 6, 14, 4}); break;
        case Icon::Annotate: p.arc(8, 6.5f, 4.0f, 4.0f, 0, 360, true); p.line(8, 10.5f, 8, 14.0f); p.disc(8, 6.5f, 1.4f); break;
        case Icon::Brush: p.line(13.5f, 2.5f, 8, 8); p.fill({8.8f, 7.2f, 6.2f, 6.6f, 3.6f, 9.4f, 2.2f, 13.8f, 6.6f, 12.4f, 9.4f, 9.8f}); break;
        case Icon::Spline: p.path({2.5f, 12.5f, 4.5f, 6.5f, 8, 8, 11.5f, 9.5f, 13.5f, 3.5f}); p.disc(2.5f, 12.5f, 1.6f); p.disc(8, 8, 1.6f); p.disc(13.5f, 3.5f, 1.6f); break;
        case Icon::Trees: p.path({5.5f, 1.5f, 9, 7, 7.5f, 7, 10, 11.5f, 1, 11.5f, 3.5f, 7, 2, 7}, true); p.line(5.5f, 11.5f, 5.5f, 14.5f); p.path({10.5f, 5.5f, 12, 5.5f, 15, 11.5f, 12, 11.5f}); p.line(12.2f, 11.5f, 12.2f, 14.5f); break;
        case Icon::Terrain: p.line(1.5f, 13, 6, 5); p.line(6, 5, 9, 10); p.line(9, 10, 11, 7.5f); p.line(11, 7.5f, 14.5f, 13); p.line(1.5f, 13, 14.5f, 13); break;
        case Icon::Line: p.line(3, 13, 13, 3); p.disc(3, 13, 1.6f); p.disc(13, 3, 1.6f); break;
        case Icon::Fill: p.path({7, 2.5f, 12.5f, 8, 7.5f, 13, 2, 7.5f}, true); p.line(5, 5, 9, 1.5f); p.fill({13, 9.5f, 14.5f, 12.2f, 13, 14, 11.5f, 12.2f}); break;
        case Icon::Eraser: p.path({8.5f, 3, 13.5f, 8, 8.5f, 13, 4.5f, 13, 2.5f, 11}, true); p.line(5.5f, 6, 10.5f, 11); p.line(2.5f, 13.5f, 13.5f, 13.5f); break;
        case Icon::Eyedropper: p.line(2.5f, 13.5f, 9.5f, 6.5f); p.path({8, 5, 11, 8}); p.fill({10, 4.5f, 12.2f, 2.3f, 13.7f, 3.8f, 11.5f, 6}); break;
        case Icon::TurnLeft: p.arc(8.5f, 8.5f, 4.8f, 4.8f, -135, 135); p.head(8.5f + 4.8f * std::cos(-135 * kPi / 180), 8.5f + 4.8f * std::sin(-135 * kPi / 180), 135); break;
        case Icon::TurnRight: p.arc(7.5f, 8.5f, 4.8f, 4.8f, -45, -315); p.head(7.5f + 4.8f * std::cos(-45 * kPi / 180), 8.5f + 4.8f * std::sin(-45 * kPi / 180), 45); break;
        case Icon::MirrorX: p.line(8, 2, 8, 14); p.fill({2.5f, 8, 6.2f, 4, 6.2f, 12}); p.path({13.5f, 8, 9.8f, 4, 9.8f, 12}, true); break;
        case Icon::MirrorY: p.line(2, 8, 14, 8); p.fill({8, 2.5f, 4, 6.2f, 12, 6.2f}); p.path({8, 13.5f, 4, 9.8f, 12, 9.8f}, true); break;
    }
}

namespace {
float icon_size(const ui::Element& e) { return e.has_class("jage-icon-btn--lg") || e.has_class("jage-icon--lg") ? 16.0f : 14.0f; }
}  // namespace

ui::Element& add_icon_button(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view tooltip, std::string_view classes) {
    ui::Element& b = add_child(parent, "Button", name, classes.empty() ? std::string("jage-icon-btn") : "jage-icon-btn " + std::string(classes));
    b.set_attribute("icon", icon_name(icon));
    b.set_attribute("tooltip", tooltip);
    b.set_attribute("aria-label", tooltip);
    b.on_paint = [icon](ui::Element& e, ui::DrawList& out, const ui::Rect& r) { const float s = std::min({icon_size(e), r.width, r.height}); draw_icon(out, icon, r, e.style().color, s); };
    return b;
}

ui::Element& add_icon_menu(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view tooltip, std::string_view choices, float menu_width) {
    ui::Element& d = add_child(parent, "Dropdown", name, "jage-icon-btn jage-icon-menu");
    d.set_attribute("icon", icon_name(icon));
    d.set_attribute("tooltip", tooltip);
    d.set_attribute("aria-label", tooltip);
    d.set_attribute("choices", choices);
    d.set_attribute("popup-width", std::to_string(static_cast<int>(menu_width)));
    d.set_selected_index(static_cast<std::size_t>(-1));  // a menu: no choice stands
    d.on_paint = [icon](ui::Element& e, ui::DrawList& out, const ui::Rect& r) { const float s = std::min({icon_size(e), r.width, r.height}); draw_icon(out, icon, r, e.style().color, s); };
    return d;
}

ui::Element& add_icon_text_button(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view name, Icon icon, std::string_view text, std::string_view tooltip, std::string_view classes) {
    ui::Element& b = add_child(parent, "Button", name, classes.empty() ? std::string("jage-btn--icon") : "jage-btn--icon " + std::string(classes), text);
    b.set_attribute("icon", icon_name(icon));
    if (!tooltip.empty()) b.set_attribute("tooltip", tooltip);
    // the icon sits in the left padding the class reserves, one step in from the border
    b.on_paint = [icon](ui::Element& e, ui::DrawList& out, const ui::Rect& r) {
        const ui::ComputedStyle& s = e.style();
        const float size = std::min(icon_size(e), r.height + s.padding[0] + s.padding[2]), left = r.x - s.padding[3];
        draw_icon(out, icon, ui::Rect{left + (s.padding[3] - size) / 2, r.y - s.padding[0], size, r.height + s.padding[0] + s.padding[2]}, e.style().color, size);
    };
    return b;
}

ui::Element& add_icon(ui::Element& parent JAGE_LIFETIMEBOUND, Icon icon, std::string_view classes) {
    ui::Element& g = add_child(parent, "VisualElement", "", classes.empty() ? std::string("jage-icon") : "jage-icon " + std::string(classes));
    g.set_picking(false);  // a glyph lets clicks through to its row or field; a clickable one turns picking back on
    set_icon(g, icon);
    return g;
}

void set_icon(ui::Element& glyph, Icon icon) {
    glyph.set_attribute("icon", icon_name(icon));
    glyph.on_paint = [icon](ui::Element& e, ui::DrawList& out, const ui::Rect& r) { draw_icon(out, icon, r, e.style().color, std::min({icon_size(e), r.width, r.height})); };
}

void segment_ends(ui::Element& group) {
    if (group.child_count() == 0) return;
    group.child(0)->add_class("jage-seg--first");
    group.child(group.child_count() - 1)->add_class("jage-seg--last");
}

std::string command_tooltip(std::string_view command, std::string_view place) {
    const EditorCommand* c = find_editor_command(command);
    if (c == nullptr) return std::string(command);
    std::string text(c->title);
    Shortcut s;
#ifdef __APPLE__
    constexpr bool kMac = true;
#else
    constexpr bool kMac = false;
#endif
    const std::string bound = command_shortcut_active(command, place);
    if (!bound.empty() && parse_shortcut(bound, s)) text += " (" + ui::shortcut_label(s, kMac) + ")";
    return text;
}

}  // namespace jage::editor
