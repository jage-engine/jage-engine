// Viewport, profiler and the panel factory.
#include "road_window.hpp"
#include "vfx_graph_preview.hpp"
#include "profile_timeline.hpp"
#include "editor_code.hpp"
#include "rewind_desk.hpp"
#include "jage/platform/time.hpp"
#include <charconv>
#include "jage/platform/dialog.hpp"
#include "jage/platform/window.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "terrain_panel.hpp"
#include "ar_gizmos.hpp"
#include "gizmo_batches.hpp"
#include "navigation_view.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/scene/origin.hpp"
#include <utility>

#include "jage/editor/bar_fit.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/orientation_gizmo.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/pen_width.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/viewport.hpp"
#include "color_picker.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/output_commands.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/menu.hpp"
#include "jage/water/dry.hpp"
#include "jage/weather/weather.hpp"
#include "streamed_world.hpp"
#include "object_brush.hpp"
#include "object_brush_panel.hpp"
#include "scene_tool.hpp"
#include "view_tools.hpp"
#include "scene_tool_presets.hpp"
#include "scene_2d_overlay.hpp"
#include "spline_tool.hpp"
#include "terrain_tool.hpp"
#include "tile_palette.hpp"

namespace jage::editor {
std::unique_ptr<Panel> make_core_panel(std::string_view id);
std::unique_ptr<Panel> make_overlay_panel(std::string_view id);  // palette_panel.cpp: palette, picker
std::unique_ptr<Panel> make_inspector_panel();
std::unique_ptr<Panel> make_attribute_window_panel(std::string_view id);
std::unique_ptr<Panel> make_assets_panel(std::string_view id);
std::unique_ptr<Panel> make_script_panel();
std::unique_ptr<Panel> make_game_panel();
std::unique_ptr<Panel> make_audio_panel();
std::unique_ptr<Panel> make_sequencer_panel();
std::unique_ptr<Panel> make_particle_panel();
std::unique_ptr<Panel> make_vfx_graph_panel();
std::unique_ptr<Panel> make_shadergraph_panel();  // shadergraph_panel.cpp
std::unique_ptr<Panel> make_build_panel();  // build_panel.cpp
std::unique_ptr<Panel> make_packages_panel();  // packages_panel.cpp
std::unique_ptr<Panel> make_about_panel();  // about_panel.cpp
std::unique_ptr<Panel> make_world_audit_panel();
std::unique_ptr<Panel> make_annotations_panel();  // annotations_panel.cpp
std::unique_ptr<Panel> make_sprite_slicer_panel();
std::unique_ptr<Panel> make_tile_palette_panel();
std::unique_ptr<Panel> make_localisation_panel(); // localisation_panel.cpp
std::unique_ptr<Panel> make_animation_panel(std::string_view id);  // animation_panels.cpp

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

// Fixed-function projection of world points for grid and markers: orbit camera, perspective with the session fov.
struct Projector {
    float cx, cy, w, h;
    Camera cam;
    // view space: the camera looks down its -z; yaw turns around y, pitch around the view x
    void to_view(float x, float y, float z, float& vx, float& vy, float& depth) const {
        const float cy_ = std::cos(cam.yaw), sy_ = std::sin(cam.yaw), cp = std::cos(cam.pitch), sp = std::sin(cam.pitch);
        float eye[3];
        camera_render_eye(cam, eye);
        const float dx = x - eye[0], dy = y - eye[1], dz = z - eye[2];
        vx = dx * cy_ + dz * sy_;
        const float forward = dx * sy_ - dz * cy_;
        vy = dy * cp - forward * sp;
        depth = dy * sp + forward * cp;
    }
    bool to_screen(float vx, float vy, float depth, float& sx, float& sy) const {
        if (depth <= 0.05f) return false;
        if (cam.orthographic) {
            const float f = (h / 2) / std::max(1e-4f, cam.ortho_size);
            sx = cx + vx * f;
            sy = cy - vy * f;
            return true;
        }
        const float f = (h / 2) / std::tan(cam.fov * 3.14159265f / 360);
        sx = cx + vx * f / depth;
        sy = cy - vy * f / depth;
        return true;
    }
    bool project(float x, float y, float z, float& sx, float& sy, float& depth) const { float vx, vy; to_view(x, y, z, vx, vy, depth); return to_screen(vx, vy, depth, sx, sy); }
    // a segment clipped at the near plane: false when wholly behind the camera
    bool segment(float x0, float y0, float z0, float x1, float y1, float z1, float& ax, float& ay, float& bx, float& by) const { float d0, d1; return segment(x0, y0, z0, x1, y1, z1, ax, ay, d0, bx, by, d1); }
    bool segment(float x0, float y0, float z0, float x1, float y1, float z1, float& ax, float& ay, float& d0, float& bx, float& by, float& d1) const {
        float vx0, vy0, vx1, vy1;
        to_view(x0, y0, z0, vx0, vy0, d0);
        to_view(x1, y1, z1, vx1, vy1, d1);
        const float near = 0.06f;
        if (d0 <= near && d1 <= near) return false;
        if (d0 <= near) { const float t = (near - d0) / (d1 - d0); vx0 += (vx1 - vx0) * t; vy0 += (vy1 - vy0) * t; d0 = near; }
        else if (d1 <= near) { const float t = (near - d1) / (d0 - d1); vx1 += (vx0 - vx1) * t; vy1 += (vy0 - vy1) * t; d1 = near; }
        return to_screen(vx0, vy0, d0, ax, ay) && to_screen(vx1, vy1, d1, bx, by);
    }
};

// Navigation, terrain and tool previews that belong to the panel.
struct Aids {
    static constexpr float kHiddenLine = 0.15f;
    ui::DrawList& out;
    const Projector& pr;
    float scale = 1;                          // pixels per point
    std::vector<OverlayMark>* marks = nullptr;  // null without a graphics backend
    void line(const float a[3], const float b[3], float width, const ui::Color& c, bool selected) {
        float ax, ay, az, bx, by, bz;
        if (!pr.segment(a[0], a[1], a[2], b[0], b[1], b[2], ax, ay, az, bx, by, bz)) return;
        if (marks == nullptr || selected) out.line(ax, ay, bx, by, width, c);
        else mark(ax, ay, az, bx, by, bz, width, c, kHiddenLine);
    }
    void dot(float px, float py, float depth, float size, const ui::Color& c, bool selected) {
        const float radii[4] = {size / 2, size / 2, size / 2, size / 2};
        if (marks == nullptr || selected) out.rect(ui::Rect{px - size / 2, py - size / 2, size, size}, c, radii);
        else mark(px, py, depth, px, py, depth, size, c, 0);
    }
    void mark(float ax, float ay, float az, float bx, float by, float bz, float width, const ui::Color& c, float hidden) {
        const float x = pr.cx - pr.w / 2, y = pr.cy - pr.h / 2;
        const float da = pr.cam.orthographic ? -az : az, db = pr.cam.orthographic ? -bz : bz;
        marks->push_back(OverlayMark{(ax - x) * scale, (ay - y) * scale, da, width * scale / 2, (bx - x) * scale, (by - y) * scale, db, hidden, {c.r, c.g, c.b, c.a}});
    }
};

// A check box each; the list stays open, so several change in one go.
std::vector<ui::MenuItem> effect_rows(Session& s, ui::Document& doc) {
    std::vector<ui::MenuItem> rows = menu_items(s, DockLayout{}, "View/Effects", [&s, &doc](std::string_view command, const Value& params) {
        (void)s.run(command, person_params(command, params));
        doc.menu().refill(effect_rows(s, doc));
    });
    for (ui::MenuItem& m : rows) m.stays = true;
    return rows;
}

// The Scene view's light, its effects with their list, and its brightness (manual 14, "Light, effects and brightness"): grey, a switch that is on lies pressed.
void build_look(Session& s, ui::Element& bar) {
    const auto seg = [](bool on) { return on ? "jage-seg jage-seg--set" : "jage-seg"; };
    ui::Element& look = add_child(bar, "VisualElement", "viewport-look", "jage-segment");
    ui::Element& light = add_child(look, "Button", "viewport-light", seg(s.view_neutral), s.view_neutral ? "Neutral light" : "Scene light");
    light.set_attribute("tooltip", "Light: the scene's own, or a neutral working light. Sky, effects and brightness stay as they are");
    light.on_click = [&s](ui::Element&) { (void)s.run("view.light", obj({{"toggle", Value(true)}})); };
    const bool on = view_effects_on(s);
    ui::Element& effects = add_icon_text_button(look, "viewport-effects", on ? Icon::Eye : Icon::EyeOff, "Effects", on ? "Effects: all off. The next click brings the chosen ones back" : "Effects: the chosen ones on", seg(on));
    effects.on_click = [&s](ui::Element&) { (void)s.run("view.effects", obj({{"toggle", Value(true)}})); };
    ui::Element& list = add_icon_button(look, "viewport-effects-list", Icon::ChevronDown, "Effects one by one", "jage-seg");
    list.on_click = [&s](ui::Element& b) {
        ui::Document* doc = b.document();
        if (doc == nullptr) return;
        doc->menu().open(bar_anchor(b), effect_rows(s, *doc));
    };
    const bool fixed = view_brightness_fixed(s);
    ui::Element& brightness = add_child(look, "Button", "viewport-brightness", seg(fixed), fixed ? "Fixed brightness" : "Game brightness");
    brightness.set_attribute("tooltip", "Brightness: fixed for working, or as the scene's camera has it in the game");
    brightness.on_click = [&s](ui::Element&) { (void)s.run("view.brightness", obj({{"toggle", Value(true)}})); };
    segment_ends(look);
}

class ViewportPanel : public Panel {
    bool has_project_overlay_ = false;
public:
    std::string_view id() const noexcept override { return "viewport"; }
    std::string_view key_mode(const Session& s) const override { return s.tool; }
    bool shows_values() const noexcept override { return has_project_overlay_; }
    void build(Session& s, ui::Element& root) override {
        has_project_overlay_ = s.overlays && !editor_code(s).corners.empty();
        if (road_window::scene(s, root)) return;
        // the scene toolbar: the tools as one segmented group, the handle position and space, frame selected
        ui::Element& bar = add_child(root, "VisualElement", "scene-toolbar", "jage-panelbar");
        if (s.active() && s.active()->hull_preview && !s.playing()) {
            auto& use = add_child(bar, "Button", "water-hull-use", "jage-seg jage-seg--on", "Use this hull");
            use.on_click = [&s](ui::Element&) {
                if (!s.active() || !s.active()->hull_preview) return;
                const auto preview = *s.active()->hull_preview;
                const auto* entity = s.active()->doc->find(preview.entity);
                if (!entity || entity->stable != preview.stable) { s.log(core::Severity::Error, "water", "The model changed. Preview the hull again."); return; }
                (void)s.run("water.excluder.add", preview.apply);
            };
            auto& cancel = add_child(bar, "Button", "water-hull-cancel", "jage-seg", "Cancel");
            cancel.on_click = [&s](ui::Element&) { (void)s.run("water.excluder.add", obj({{"hull", Value("Cancel")}})); };
        }
        ui::Element& tools = add_child(bar, "VisualElement", "scene-tools", "jage-segment");
        struct ToolButton { const char* tool; Icon icon; const char* command; };
        for (const ToolButton& t : {ToolButton{"hand", Icon::Hand, "tool.hand"}, ToolButton{"select", Icon::Select, "tool.select"}, ToolButton{"move", Icon::Move, "tool.move"}, ToolButton{"rotate", Icon::Rotate, "tool.rotate"},
                                    ToolButton{"scale", Icon::Scale, "tool.scale"}, ToolButton{"rect", Icon::Rect, "tool.rect"}, ToolButton{"transform", Icon::Transform, "tool.transform"}, ToolButton{"terrain", Icon::Terrain, "tool.terrain"}, ToolButton{"paint", Icon::Trees, "tool.paint"}}) {
            ui::Element& b = add_icon_button(tools, std::string("tool-") + t.tool, t.icon, command_tooltip(t.command), s.tool == t.tool ? "jage-seg jage-seg--on" : "jage-seg");
            const std::string c = t.command;
            b.on_click = [&s, c](ui::Element&) { (void)s.run(c); };
        }
        // the spline tool stands in the group while a spline is selected or the tool is chosen
        if (s.tool == "spline" || spline_selected(s)) {
            ui::Element& b = add_icon_button(tools, "tool-spline", Icon::Spline, command_tooltip("tool.spline"), s.tool == "spline" ? "jage-seg jage-seg--on" : "jage-seg");
            b.on_click = [&s](ui::Element&) { (void)s.run("tool.spline"); };
        }
        // the project's own brushes
        if (!s.playing()) {
            SceneTools& own = scene_tools(s);
            const SceneTools::Tool* chosen = own.active();
            for (const SceneTools::Tool& t : own.list()) {
                if (!t.info.problem.empty()) continue;
                ui::Element& b = add_icon_button(tools, "tool-scene-" + t.info.type, Icon::Brush, t.info.title, chosen == &t ? "jage-seg jage-seg--on" : "jage-seg");
                b.on_click = [&s, type = t.info.type](ui::Element&) { (void)s.run("tool.scene", obj({{"tool", Value(type)}})); };
            }
        }
        // the tools of libraries
        if (!s.playing()) {
            const ViewTool* const chosen = view_tools(s).active();
            for (const ViewTool& t : view_tool_registry.all()) {
                if (t.offered != nullptr && !t.offered(s)) continue;
                ui::Element& b = add_icon_button(tools, "tool-library-" + std::string(t.id), Icon::Brush, std::string(t.title), chosen == &t ? "jage-seg jage-seg--on" : "jage-seg");
                b.on_click = [&s, id = std::string(t.id)](ui::Element&) { (void)s.run("tool.scene", obj({{"tool", Value(id)}})); };
            }
        }
        segment_ends(tools);
        ui::Element& mode_2d = add_child(bar, "Button", "viewport-2d", s.camera.mode_2d ? "jage-seg jage-seg--on" : "jage-seg", "2D");
        mode_2d.set_attribute("tooltip", command_tooltip("view.2d"));
        mode_2d.on_click = [&s](ui::Element&) { (void)s.run("view.2d", obj({{"toggle", Value(true)}})); };
        if (s.camera.mode_2d) {
            ui::Element& gp_seg = add_child(bar, "VisualElement", "viewport-2d-controls", "jage-segment");
            ui::Element& gp = add_child(gp_seg, "Button", "viewport-game-pixels", s.view_game_pixels ? "jage-seg jage-seg--on" : "jage-seg", "Game Pixels");
            gp.set_attribute("tooltip", command_tooltip("view.game_pixels"));
            gp.on_click = [&s](ui::Element&) {
                const CommandResult r = s.run("view.game_pixels", obj({{"toggle", Value(true)}}));
                if (!r.ok) s.note_in_view(r.error);
            };
            ui::Element& gp_preset = add_icon_text_button(gp_seg, "viewport-game-pixels-preset", Icon::ChevronDown, s.view_game_pixels_preset, "Resolution preset for Game Pixels (shared with the Game tab)", "jage-seg");
            gp_preset.on_click = [&s](ui::Element& b) {
                if (b.document() == nullptr) return;
                std::vector<ui::MenuItem> items;
                const std::vector<GamePreset> presets = game_view(s).presets();
                for (const GamePreset& p : presets) {
                    ui::MenuItem m;
                    m.name = "game-pixels-preset-" + p.name;
                    m.text = p.name;
                    m.checked = p.name == s.view_game_pixels_preset;
                    m.run = [&s, name = p.name] { (void)s.run("view.game_pixels", obj({{"preset", Value(name)}})); };
                    items.push_back(std::move(m));
                }
                b.document()->menu().open(bar_anchor(b), std::move(items));
            };
            const float view_w = std::max(1.0f, static_cast<float>(scene_view(s).width()) / std::max(0.5f, scene_view(s).scale()));
            const float view_h = std::max(1.0f, static_cast<float>(scene_view(s).height()) / std::max(0.5f, scene_view(s).scale()));
            ui::Element& zoom = add_icon_text_button(gp_seg, "viewport-2d-zoom", Icon::ChevronDown, zoom_label_2d(s, view_w, view_h), game_pixels_active(s) ? "Whole-number enlargement while Game Pixels is on" : "2D zoom level relative to 1:1 artwork pixels", "jage-seg");
            zoom.on_click = [&s](ui::Element& b) {
                if (b.document() == nullptr) return;
                const ui::Element* canvas = b.document()->root().find("viewport-canvas");
                const float w_pts = canvas != nullptr && canvas->box().world.width > 1.0f ? canvas->box().world.width : std::max(1.0f, static_cast<float>(scene_view(s).width()) / std::max(0.5f, scene_view(s).scale()));
                const float h_pts = canvas != nullptr && canvas->box().world.height > 1.0f ? canvas->box().world.height : std::max(1.0f, static_cast<float>(scene_view(s).height()) / std::max(0.5f, scene_view(s).scale()));
                const float dpi = std::max(0.5f, scene_view(s).scale());
                std::vector<ui::MenuItem> items;
                if (game_pixels_active(s)) {
                    const std::uint32_t px_w = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(w_pts * dpi)), 8u, 8192u);
                    const std::uint32_t px_h = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(h_pts * dpi)), 8u, 8192u);
                    const GamePixelsCamera gpc = game_pixels_camera(s, px_w, px_h);
                    {
                        ui::MenuItem preset_item;
                        preset_item.name = "zoom-2d-preset";
                        preset_item.text = "Preset (" + std::to_string(std::max(1, core::saturate_cast<int>(std::round(gpc.base_scale)))) + "x)";
                        preset_item.checked = s.view_game_pixels_zoom == 0;
                        preset_item.run = [&s] { (void)s.run("view.game_pixels", obj({{"zoom", Value(0.0)}})); };
                        items.push_back(std::move(preset_item));
                    }
                    for (const int mult : {1, 2, 3, 4, 6, 8}) {
                        ui::MenuItem m;
                        m.name = "zoom-2d-" + std::to_string(mult) + "x";
                        m.text = mult == 1 ? "1:1" : std::to_string(mult) + "x";
                        m.checked = s.view_game_pixels_zoom == mult;
                        m.run = [&s, mult] { (void)s.run("view.game_pixels", obj({{"zoom", Value(static_cast<double>(mult))}})); };
                        items.push_back(std::move(m));
                    }
                    b.document()->menu().open(bar_anchor(b), std::move(items));
                    return;
                }
                struct Choice { const char* label; float ratio; };
                static constexpr Choice kZooms[] = {{"1:1", 1.0f}, {"2x", 2.0f}, {"3x", 3.0f}, {"4x", 4.0f}, {"6x", 6.0f}, {"8x", 8.0f}, {"50%", 0.5f}, {"25%", 0.25f}};
                const float cur = scene_2d_zoom_ratio(s, w_pts, h_pts, dpi);
                for (const Choice& c : kZooms) {
                    ui::MenuItem m;
                    m.name = std::string("zoom-2d-") + c.label;
                    m.text = c.label;
                    m.checked = std::fabs(cur - c.ratio) < 0.05f * std::max(1.0f, c.ratio);
                    m.run = [&s, h_pts, dpi, ratio = c.ratio] {
                        const float ortho = scene_2d_ortho_for_zoom(s, h_pts, dpi, ratio);
                        (void)s.run("view.camera", obj({{"ortho_size", Value(static_cast<double>(ortho))}}));
                    };
                    items.push_back(std::move(m));
                }
                b.document()->menu().open(bar_anchor(b), std::move(items));
            };
            segment_ends(gp_seg);
            if (s.tool == "rect" && s.selection().size() == 1) {
                float sz_m[2] = {0.0f, 0.0f}, sz_px[2] = {0.0f, 0.0f};
                const scene::LocalId primary = s.primary();
                if (entity_rect_size_2d(s, primary, sz_m, sz_px)) {
                    ui::Element& rect_sz = add_child(bar, "VisualElement", "rect-2d-size", "jage-segment");
                    struct Dim { const char* name; int axis; bool pixels; float value; const char* tip; };
                    const Dim dims[] = {
                        {"rect-size-w-px", 0, true, sz_px[0], "Rect local width in artwork pixels (rect.size)"},
                        {"rect-size-h-px", 1, true, sz_px[1], "Rect local height in artwork pixels (rect.size)"},
                        {"rect-size-w-m", 0, false, sz_m[0], "Rect local width in metres (rect.size)"},
                        {"rect-size-h-m", 1, false, sz_m[1], "Rect local height in metres (rect.size)"},
                    };
                    for (const Dim& dm : dims) {
                        const std::string shown = format_rect_dim(dm.value, dm.pixels);
                        ui::Element& tf = add_child(rect_sz, "TextField", dm.name, "jage-snap-step", shown);
                        tf.set_attribute("is-delayed", "true");
                        tf.set_attribute("tooltip", dm.tip);
                        tf.on_change = [&s, ax = dm.axis, pixels = dm.pixels](ui::Element& e) {
                            const scene::LocalId id = s.primary();
                            float cur_m[2] = {0.0f, 0.0f}, cur_px[2] = {0.0f, 0.0f};
                            const bool ok_cur = entity_rect_size_2d(s, id, cur_m, cur_px);
                            const double cur = ok_cur ? static_cast<double>(pixels ? cur_px[ax] : cur_m[ax]) : 1.0;
                            std::string raw = e.text();
                            if (raw.ends_with("px")) raw.resize(raw.size() - 2);
                            else if (raw.ends_with("m")) raw.resize(raw.size() - 1);
                            double v = 0.0;
                            if (!ui::eval_number_expression(raw, cur, v) || !(v > 0.0)) {
                                if (ok_cur) e.set_text(format_rect_dim(pixels ? cur_px[ax] : cur_m[ax], pixels));
                                return;
                            }
                            const CommandResult r = s.run("rect.size", obj({
                                {"id", Value(id.str())},
                                {ax == 0 ? "width" : "height", Value(v)},
                                {"unit", Value(pixels ? "px" : "m")},
                            }));
                            if (!r.ok) {
                                s.note_in_view(r.error);
                                if (ok_cur) e.set_text(format_rect_dim(pixels ? cur_px[ax] : cur_m[ax], pixels));
                            } else if (entity_rect_size_2d(s, id, cur_m, cur_px)) {
                                e.set_text(format_rect_dim(pixels ? cur_px[ax] : cur_m[ax], pixels));
                            }
                        };
                    }
                    segment_ends(rect_sz);
                }
            }
        }
        ui::Element& handles = add_child(bar, "VisualElement", "scene-handles", "jage-segment");
        ui::Element& pivot = add_icon_text_button(handles, "tool-pivot", s.pivot_center ? Icon::Center : Icon::Pivot, s.pivot_center ? "Center" : "Pivot", command_tooltip("view.pivot"), "jage-seg");
        pivot.on_click = [&s](ui::Element&) { (void)s.run("view.pivot", obj({{"toggle", Value(true)}})); };
        ui::Element& space = add_icon_text_button(handles, "tool-space", s.space_local ? Icon::Local : Icon::Global, s.space_local ? "Local" : "Global", command_tooltip("view.space"), "jage-seg");
        space.on_click = [&s](ui::Element&) { (void)s.run("view.space", obj({{"toggle", Value(true)}})); };
        ui::Element& snap = add_icon_button(handles, "tool-snap", Icon::Snap, command_tooltip("view.snap"), s.snap.enabled ? "jage-seg jage-seg--on" : "jage-seg");
        snap.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"enabled", Value(!s.snap.enabled)}})); };
        ui::Element& to_grid = add_icon_button(handles, "tool-snap-world", Icon::WorldGrid, "World grid: moves land on the grid instead of counting from where they began", s.snap.world ? "jage-seg jage-seg--on" : "jage-seg");
        to_grid.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"world", Value(!s.snap.world)}})); };
        struct Step { const char* name; const char* field; float value; const char* tooltip; const char* values; };
        for (const Step& k : {Step{"snap-move", "move", s.snap.move, "The step of moves and the grid, in metres", "0.05,0.1,0.25,0.5,1,2,5"}, Step{"snap-rotate", "rotate", s.snap.rotate, "The step of rotations, in degrees", "1,5,10,15,30,45,90"}, Step{"snap-scale", "scale", s.snap.scale, "The step of scale factors", "0.01,0.05,0.1,0.25,0.5,1"}}) {
            char text[24];
            std::snprintf(text, sizeof text, "%g", static_cast<double>(k.value));
            ui::Element& t = add_child(handles, "TextField", k.name, "jage-snap-step", text);
            t.set_attribute("is-delayed", "true");
            t.set_attribute("tooltip", k.tooltip);
            t.set_attribute("values", k.values);
            t.on_change = [&s, field = k.field, before = std::string(text), cur = static_cast<double>(k.value)](ui::Element& e) {
                double v = 0;
                if (!ui::eval_number_expression(e.text(), cur, v) || !s.run("view.snap", obj({{field, Value(v)}})).ok) e.set_text(before);
            };
        }
        if (s.camera.mode_2d) {
            ui::Element& spx = add_child(handles, "Button", "tool-snap-pixel", s.snap.pixel ? "jage-seg jage-seg--on" : "jage-seg", "Px");
            spx.set_attribute("tooltip", "Pixel snapping: 2D drags land on whole artwork pixels from the scene's 2D camera");
            spx.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"pixel", Value(!s.snap.pixel)}})); };
            ui::Element& scell = add_child(handles, "Button", "tool-snap-cell", s.snap.cell ? "jage-seg jage-seg--on" : "jage-seg", "Cell");
            scell.set_attribute("tooltip", "Cell snapping: 2D drags land on the chosen tile layer's cell grid");
            scell.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"cell", Value(!s.snap.cell)}})); };
            ui::Element& sneigh = add_child(handles, "Button", "tool-snap-neighbour", s.snap.neighbour ? "jage-seg jage-seg--on" : "jage-seg", "Edges");
            sneigh.set_attribute("tooltip", "Neighbour snapping: 2D drags snap to edges, centres and pivots of nearby sprites");
            sneigh.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"neighbour", Value(!s.snap.neighbour)}})); };
        } else {
            ui::Element& surface = add_icon_button(handles, "tool-snap-surface", Icon::Surface, "Surface snapping: the move gizmo's centre sets the selection onto what is under the pointer (hold Shift for one drag)", s.snap.surface ? "jage-seg jage-seg--on" : "jage-seg");
            surface.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"surface", Value(!s.snap.surface)}})); };
            ui::Element& align = add_icon_button(handles, "tool-snap-align", Icon::Align, "On a surface the selection turns along its normal", s.snap.align ? "jage-seg jage-seg--on" : "jage-seg");
            align.on_click = [&s](ui::Element&) { (void)s.run("view.snap", obj({{"align", Value(!s.snap.align)}})); };
        }
        segment_ends(handles);
        ui::Element& helpers = add_icon_text_button(bar, "scene-helpers", Icon::ChevronDown, "Helpers", command_tooltip("view.helpers"), s.helpers.show == HelperShow::Selected ? "jage-helpers" : "jage-helpers jage-seg--on");  // one width in every state: a longer text would move the view
        helpers.on_click = [&s](ui::Element& b) {
            if (b.document() == nullptr) return;
            b.document()->menu().open(bar_anchor(b), menu_items(s, DockLayout{}, "View/Helpers", [&s](std::string_view command, const Value& params) { (void)s.run(command, person_params(command, params)); }));
        };
        if (s.camera.mode_2d) {
            const bool all_ov = s.overlays && s.view_overlays.tiles && s.view_overlays.lights_2d && s.view_overlays.occluders_2d && s.view_overlays.camera_2d && s.view_overlays.colliders_2d;
            ui::Element& overlays_btn = add_icon_text_button(bar, "scene-overlays", Icon::ChevronDown, "Overlays", command_tooltip("view.overlays"), all_ov ? "jage-helpers jage-seg--on" : "jage-helpers");
            overlays_btn.on_click = [&s](ui::Element& b) {
                if (b.document() == nullptr) return;
                b.document()->menu().open(bar_anchor(b), menu_items(s, DockLayout{}, "View/Overlays", [&s](std::string_view command, const Value& params) { (void)s.run(command, person_params(command, params)); }));
            };
        }
        add_child(bar, "VisualElement", "", "jage-grow");
        build_preview(s, bar);
        auto& fx = graph_preview(s);
        build_look(s, bar);
        if (!s.playing()) {
            ui::Element& animate = add_child(bar, "Button", "viewport-animate", s.view_animate ? "jage-seg jage-seg--on" : "jage-seg", "Animate");
            animate.set_attribute("tooltip", command_tooltip("view.animate"));
            animate.on_click = [&s](ui::Element&) { (void)s.run("view.animate", obj({{"on", Value(!s.view_animate)}})); };
            if (!s.edit_schemas().empty()) {
                ui::Element& systems = add_icon_text_button(bar, "viewport-systems", Icon::ChevronDown, "Systems", command_tooltip("view.systems"), s.edit_systems_on ? "jage-seg--on" : "");
                systems.on_click = [&s](ui::Element& b) {
                    if (b.document() == nullptr) return;
                    b.document()->menu().open(b.box().world, menu_items(s, DockLayout{}, "View/Scene View Systems", [&s](std::string_view command, const Value& params) { (void)s.run(command, person_params(command, params)); }));
                };
            }
            auto& toggle = add_child(bar, "Button", "vfx-preview", fx.enabled ? "jage-seg jage-seg--on" : "jage-seg", "VFX");
            toggle.set_attribute("tooltip", "Preview particle graphs in the Scene view");
            toggle.on_click = [&s](ui::Element&) {
                const auto& state = graph_preview(s);
                const auto* selected = s.active() ? s.active()->doc->find(s.primary()) : nullptr;
                const bool all = !selected || !selected->components.contains("ParticleGraph");
                (void)s.run("vfxgraph.preview", obj({{"enabled", Value(!state.enabled)}, {"all", Value(all)}}));
            };
        }
        add_child(bar, "Label", "viewport-status", "jage-meta jage-view-status", status(s));
        ui::Element& scale = add_icon_text_button(bar, "viewport-scale", Icon::ChevronDown, s.view_scale == 0 ? "Auto" : std::to_string(s.view_scale) + "%", command_tooltip("view.scale"));
        scale.on_click = [&s](ui::Element& b) {
            if (b.document() == nullptr) return;
            b.document()->menu().open(bar_anchor(b), menu_items(s, DockLayout{}, "View/Render Scale", [&s](std::string_view command, const Value& params) { (void)s.run(command, person_params(command, params)); }));
        };
        ui::Element& speed = add_child(bar, "TextField", "viewport-fly-speed", "jage-fly-speed", fly_speed_text(s.fly_speed));
        speed.set_attribute("is-delayed", "true");
        speed.set_attribute("tooltip", command_tooltip("view.fly_speed"));
        speed.set_attribute("values", "1 m/s,2 m/s,5 m/s,10 m/s,25 m/s,50 m/s,100 m/s");
        speed.on_change = [this, &s](ui::Element& f) {
            std::string_view raw = f.text();
            while (!raw.empty() && raw.back() == ' ') raw.remove_suffix(1);
            if (raw.ends_with("m/s")) raw.remove_suffix(3);
            double v = 0;
            if (!ui::eval_number_expression(raw, static_cast<double>(s.fly_speed), v) || !s.run("view.fly_speed", obj({{"speed", Value(v)}})).ok) {
                shown_speed_ = 0;
                f.set_text(fly_speed_text(s.fly_speed));
            }
        };
        shown_speed_ = s.fly_speed;
        const std::string_view current_mode = scene_view(s).draw_mode();
        const DrawModeInfo* active_mode = find_scene_draw_mode(current_mode);
        ui::Element& draw_mode = add_child(bar, "Button", "viewport-draw-mode",
                                           current_mode != "shaded" ? "jage-draw-mode jage-seg--on" : "jage-draw-mode");
        draw_mode.set_attribute("tooltip", command_tooltip("view.draw_mode"));
        add_child(draw_mode, "Label", "viewport-draw-mode-label", "jage-draw-mode__label", active_mode != nullptr ? std::string(active_mode->title) : std::string("Shaded")).set_picking(false);
        add_child(draw_mode, "VisualElement", "", "jage-dropdown__arrow").set_picking(false);
        draw_mode.on_click = [&s](ui::Element& e) {
            ui::Document* doc = e.document();
            if (doc == nullptr) return;
            const std::string_view cur_id = scene_view(s).draw_mode();
            std::vector<ui::MenuItem> items;
            std::string_view group;
            for (const DrawModeInfo& m : scene_draw_modes()) {
                if (!group.empty() && m.group != group) items.push_back(ui::MenuItem::line());
                group = m.group;
                ui::MenuItem mi;
                mi.name = "draw-mode-" + std::string(m.id);
                mi.text = std::string(m.title);
                mi.checked = cur_id == m.id;
                mi.run = [&s, id = std::string(m.id)] { (void)s.run("view.draw_mode", obj({{"mode", Value(id)}})); };
                items.push_back(std::move(mi));
            }
            doc->menu().open(bar_anchor(e), std::move(items));
        };
        ui::Element& focus = add_icon_button(bar, "viewport-focus", Icon::Focus, command_tooltip("view.focus"));
        focus.on_click = [&s](ui::Element&) { (void)s.run("view.focus"); };
        const ViewportAnnotateState& ann_st = viewport_annotate_state(s);
        ui::Element& ann_btn = add_icon_button(bar, "viewport-annotate", Icon::Annotate, command_tooltip("annotate.open"),
                                               ann_st.active ? "jage-mode--on" : "");
        ann_btn.on_click = [&s](ui::Element&) { (void)s.run("annotate.open"); };
        add_picture_buttons(s, bar, "scene");
        if (ann_st.active) build_annotate_bar(s, root);
        if (s.tool == "terrain") build_terrain_bar(s, root);
        if (s.tool == "spline" && spline_tool_active(s)) build_spline_bar(s, root);
        if (const SceneTools::Tool* own = scene_tools(s).active(); own != nullptr) build_scene_tool_bar(s, *own, root);
        if (s.tool == kPaintTool && !s.playing() && s.has_project()) build_paint_bar(s, root);
        if (fx.enabled && !s.playing()) {
            auto& row = add_child(root, "VisualElement", "vfx-playback", "jage-annotate-bar jage-annotate-bar--wrap");
            auto& scope = add_child(row, "Dropdown", "vfx-scope", "jage-field__slider");
            scope.set_attribute("choices", "Selection,All effects");
            scope.set_selected_index(fx.all ? 1 : 0);
            scope.on_change = [&s](ui::Element& e) { (void)s.run("vfxgraph.preview", obj({{"all", Value(e.selected_index() == 1)}})); };
            auto& play = add_icon_button(row, "vfx-play", fx.playing ? Icon::Pause : Icon::Play, fx.playing ? "Pause" : "Play", "jage-seg");
            play.on_click = [&s](ui::Element&) { (void)s.run("vfxgraph.preview", obj({{"play", Value(!graph_preview(s).playing)}})); };
            auto& restart = add_icon_button(row, "vfx-restart", Icon::Refresh, "Restart", "jage-seg");
            restart.on_click = [&s](ui::Element&) { (void)s.run("vfxgraph.preview", obj({{"restart", Value(true)}, {"play", Value(true)}})); };
            auto& scrub = add_child(row, "Slider", "vfx-time", "jage-field__slider jage-grow");
            scrub.set_attribute("low", "0");
            scrub.set_attribute("high", std::to_string(fx.duration));
            scrub.set_value(fx.time);
            scrub.on_change = [&s](ui::Element& e) { (void)s.run("vfxgraph.preview", obj({{"time", Value(e.value())}})); };
            auto& multiplier = add_child(row, "Dropdown", "vfx-speed", "jage-field__slider");
            multiplier.set_attribute("choices", "0.25x,0.5x,1x,2x,4x");
            multiplier.set_selected_index(fx.speed <= 0.25 ? 0 : fx.speed <= 0.5 ? 1 : fx.speed <= 1 ? 2 : fx.speed <= 2 ? 3 : 4);
            multiplier.on_change = [&s](ui::Element& e) {
                (void)s.run("vfxgraph.preview", obj({{"speed", Value(std::ldexp(0.25, static_cast<int>(e.selected_index())))}}));
            };
        }
        ui::Element& stage = add_child(root, "VisualElement", "viewport-stage", "jage-grow");
        ui::Element& canvas = add_child(stage, "Canvas", "viewport-canvas", "jage-viewport jage-grow");
        canvas.set_picking(true);
        canvas.set_focusable(true);
        canvas.on_paint = [this, &s](ui::Element& e, ui::DrawList& out, const ui::Rect& r) { paint(s, e, out, r); };
        canvas.set_takes_wheel(true);
        canvas.on_pointer = [this, &s](ui::Element& e, const ui::PointerEventRef& ev) { pointer(s, e, ev); };
        ui::Element& note = add_child(stage, "Label", "viewport-fly-note", note_on_ ? kNoteOn : kNoteOff, fly_note(s));
        note.set_picking(false);
        add_child(stage, "Label", "viewport-library-note", library_note_.empty() || note_on_ ? kNoteOff : kNoteOn, library_note_).set_picking(false);
        ui::Element& preparing = add_child(stage, "Label", "viewport-preparing", kNoteOff);
        preparing.set_picking(false);
        prepared_note_.clear();
        play_note_.clear();
        ui::Element& nothing = add_child(stage, "VisualElement", "viewport-nothing", nothing_.empty() ? kNothingOff : kNothingOn);
        add_child(nothing, "Label", "viewport-nothing-text", "jage-viewport-nothing__text", nothing_).set_picking(false);
        ui::Element& go = add_child(nothing, "Button", "viewport-nothing-go", way_back_ ? "jage-seg" : "jage-seg jage-viewport-nothing__go--off", "Go there");
        go.set_attribute("tooltip", command_tooltip("world.go_to"));
        go.on_click = [&s](ui::Element&) { (void)s.run("world.go_to"); };
        add_child(stage, "Label", "viewport-unmoved", unmoved_for_ > 0 ? kNoteUnmoved : kNoteOff, s.unmoved).set_picking(false);
        if (s.view_frame_time) add_child(canvas, "Label", "viewport-frame-time", "jage-viewport-note jage-viewport-note--times", scene_view(s).frame_time_text()).set_picking(false);
        add_child(canvas, "VisualElement", "viewport-zone-tags", "jage-zone-tags").set_picking(false);
        shown_tags_.clear();
        times_shown_ = 0;
        std::size_t hidden = 0;
        if (!s.playing()) for (const HiddenGroup& g : hidden_groups(s)) hidden += g.entities.size();
        if (hidden != 0) {
            ui::Element& sign = add_child(stage, "Button", "viewport-hidden", "jage-viewport-note jage-viewport-note--hidden", std::to_string(hidden) + " hidden");
            sign.set_attribute("tooltip", "What is hidden while editing, and Show for all, a group or one");
            sign.on_click = [&s](ui::Element& e) { if (e.document() != nullptr) e.document()->menu().open(e.box().world, hidden_menu(s)); };
        }
        if (std::exchange(offered_, s.edit_marks.shown_revision) != s.edit_marks.shown_revision) offer_ = kOfferSeconds;
        offer_ = shown_step_is_next(s) ? offer_ : 0;
        if (offer_ > 0) {
            ui::Element& line = add_child(stage, "Button", "viewport-shown", "jage-viewport-note jage-viewport-note--shown", std::to_string(s.edit_marks.shown) + " shown. Undo");
            line.set_attribute("tooltip", "Hides them again; " + command_tooltip("edit.undo"));
            line.on_click = [&s](ui::Element&) { if (shown_step_is_next(s)) (void)s.run("edit.undo"); };
        }
        build_annotate_notice(s, stage);
        if (ann_st.active) add_child(stage, "VisualElement", "viewport-ann-frame", "jage-annotate-frame").set_picking(false);
        canvas.on_drag_over = [this, &s](ui::Element& e, ui::DragEvent& ev) { drop_.over(s, e.box().world, ev); e.mark_paint_dirty(); };
        canvas.on_drop = [this, &s](ui::Element& e, ui::DragEvent& ev) { drop_.drop(s, e.box().world, ev); e.mark_paint_dirty(); };
        canvas.on_drag_leave = [this](ui::Element& e) { drop_.leave(); e.mark_paint_dirty(); };
        drop_.leave();
        shown_orient_label_ = orientation_gizmo_label(s.camera);
        shown_orient_ortho_ = s.camera.orthographic;
        shown_orient_on_ = s.overlays && !s.camera.mode_2d;
        ui::Element& proj = add_child(stage, "Button", "viewport-projection", orient_label_class(shown_orient_on_, s.camera.orthographic), shown_orient_label_);
        proj.set_attribute("tooltip", command_tooltip("view.projection"));
        proj.on_click = [&s](ui::Element&) { (void)s.run("view.projection", obj({{"toggle", Value(true)}})); };
        build_camera_preview_overlay(s, stage);
        if (has_project_overlay_) build_project_overlays(s, stage);
        if (ann_st.active) proj.set_inline_property("display", "none");  // the picture does not turn
        show_annotate(s, root);
    }
    // the brush outlines, and the greybox itself where no renderer draws it: a change repaints the canvas
    void tick(Session& s, ui::Element& root, float dt) override {
        if (auto* map = root.find("road-map")) { road_window::preview(s, *map); return; }
        const bool edited = std::exchange(painted_edits_, s.edit_count()) != s.edit_count();
        const TilePalette* tp = find_tile_palette(s);
        const bool tile_changed = tp != nullptr && std::exchange(tile_palette_rev_, tp->revision()) != tp->revision();
        if (csg_preview_update(s, false, !scene_view(s).available()) || edited || tile_changed) if (ui::Element* c = root.find("viewport-canvas")) c->mark_paint_dirty();
        if (auto* scrub = root.find("vfx-time"); scrub && graph_preview(s).running())
            scrub->set_value(std::min(graph_preview(s).time, graph_preview(s).duration));
        show_speed(s, root, dt);
        show_library_note(s, root);
        show_preparing(s, root, dt);
        show_unmoved(s, root, dt);
        show_nothing(s, root, dt);
        viewport_annotate_tick(s, dt);
        show_annotate(s, root);
        if (offer_ > 0 && ((offer_ -= dt) <= 0 || !shown_step_is_next(s))) { offer_ = 0; if (ui::Element* line = root.find("viewport-shown")) line->set_attribute("class", kNoteOff); }
        // four times a second: a text that changed with every frame would lay the window out with every frame
        if ((times_shown_ += dt) >= 0.25f) {
            times_shown_ = 0;
            if (ui::Element* times = s.view_frame_time ? root.find("viewport-frame-time") : nullptr) { std::string text = scene_view(s).frame_time_text(); if (text != times->text()) times->set_text(std::move(text)); }
        }
        sync_orient_label(s, root);
        sync_zone_tags(s, root);
        if (ui::Element* line = root.find("scene-tool-status")) if (const std::string text = scene_tools(s).status(); text != line->text()) line->set_text(text);
        sync_paint_bar(s, root);
        // a pointer that rests over a mesh has its triangles read ahead of a snap
        if (rest_ >= 0 && (rest_ += dt) > 0.1f) { rest_ = -1; if (const ui::Element* c = root.find("viewport-canvas")) warm_surface(s, c->box().world.width, c->box().world.height, last_x_ - c->box().world.x, last_y_ - c->box().world.y); }
        // a drag that stood on a mesh's bounds goes on once its triangles are there
        if (ui::Element* c = root.find("viewport-canvas"); c != nullptr && gizmo_handle_ != GizmoHandle::None && moved_ && drag_pending(s)) { drag_gizmo(s, c->box().world, last_x_, last_y_, true); c->mark_paint_dirty(); }
    }
    // neither this question nor a drawing makes the brush: its settings go into the preferences
    bool holds_pointer(Session& s) override {
        return road_window::state(s).drag.active || scene_gizmo_dragging(s) || stroking(s);
    }
    // A tool of the view has the held left button.
    bool stroking(Session& s) const { return !field_drag_.empty() || stroke_held(s); }
    // A streamed world with nothing around the camera and nothing on its way says so, with the way back; a second of it, so loading and a fast flight show nothing.
    void show_nothing(Session& s, ui::Element& root, float dt) {
        if ((nothing_looked_ += dt) < 0.25f) return;
        const float since = std::exchange(nothing_looked_, 0.0f);
        SceneView& v = scene_view(s);
        const StreamedWorld* w = v.streamed();
        const bool nothing = w != nullptr && v.stream_world() != nullptr && !s.playing() && w->nothing_at(*v.stream_world(), s.camera);
        nothing_for_ = nothing ? nothing_for_ + since : 0;
        bool way_back = false;
        std::string text = nothing_for_ >= kNothingSeconds ? w->nothing_text(s.camera, way_back) : std::string();
        if (text == nothing_ && way_back == way_back_) return;
        nothing_ = std::move(text);
        way_back_ = way_back;
        if (ui::Element* line = root.find("viewport-nothing")) line->set_attribute("class", nothing_.empty() ? kNothingOff : kNothingOn);
        if (ui::Element* label = root.find("viewport-nothing-text"); label != nullptr && !nothing_.empty()) label->set_text(nothing_);
        if (ui::Element* go = root.find("viewport-nothing-go")) go->set_attribute("class", way_back_ ? "jage-seg" : "jage-seg jage-viewport-nothing__go--off");
    }
    // An undo or redo that did nothing says why, in the view for some seconds and in the status line.
    void show_unmoved(Session& s, ui::Element& root, float dt) {
        ui::Element* line = root.find("viewport-unmoved");
        if (line == nullptr) return;
        if (std::exchange(unmoved_seen_, s.unmoved_count) != s.unmoved_count) {
            unmoved_for_ = kOfferSeconds;
            line->set_text(s.unmoved);
            line->set_attribute("class", kNoteUnmoved);
        } else if (unmoved_for_ > 0 && (unmoved_for_ -= dt) <= 0) {
            line->set_attribute("class", kNoteOff);
        }
    }
    // What the libraries say of the picture; the fly speed stands in the same corner and goes first.
    void show_library_note(Session& s, ui::Element& root) {
        ui::Element* line = root.find("viewport-library-note");
        if (line == nullptr) return;
        std::string note;
        for (const ViewNote& n : view_note_registry.all())
            if (const std::string_view text = n.text != nullptr ? n.text(s) : std::string_view(); !text.empty()) note += (note.empty() ? "" : ", ") + std::string(text);
        if (note != library_note_) line->set_text(library_note_ = std::move(note));
        const char* const as = library_note_.empty() || note_on_ ? kNoteOff : kNoteOn;
        if (line->attribute("class") != as) line->set_attribute("class", as);
    }
    // While the renderer's shaders or a draw mode's compile the view says how far they are; a filled cache is through before a person could read it.
    void show_preparing(Session& s, ui::Element& root, float dt) {
        ui::Element* line = root.find("viewport-preparing");
        if (line == nullptr) return;
        if (std::string note = s.play_note(); !note.empty() || !play_note_.empty()) {
            if (note == play_note_) return;
            play_note_ = std::move(note);
            prepared_note_.clear();
            line->set_attribute("class", play_note_.empty() ? kNoteOff : "jage-viewport-note jage-viewport-note--preparing");
            line->set_text(play_note_);
            return;
        }
        const SceneView& view = scene_view(s);
        std::size_t done = 0, total = 0;
        const bool batch = view.preparing(done, total);
        const std::size_t left = batch ? 0 : view.mode_waiting();
        prepared_for_ = batch || left != 0 ? prepared_for_ + dt : 0;
        std::string note;
        if (prepared_for_ > kPrepareSeconds) note = batch ? "Preparing shaders, " + std::to_string(done) + " of " + std::to_string(total) : mode_preparing_note(view.draw_mode(), left);
        if (note == prepared_note_) return;
        prepared_note_ = std::move(note);
        line->set_attribute("class", prepared_note_.empty() ? kNoteOff : "jage-viewport-note jage-viewport-note--preparing");
        if (!prepared_note_.empty()) line->set_text(prepared_note_);
    }
    static constexpr float kPrepareSeconds = 0.25f;
    // What stands in the view while flying: the speed, above the set one the speed of the moment in two digits, and the keys until the wheel was used.
    static std::string fly_note(Session& s) {
        const FlyKeys& fly = scene_view(s).fly;
        float speed = s.fly_speed;
        if (fly.rate > speed * 1.01f) { const float digit = std::pow(10.0f, std::floor(std::log10(fly.rate)) - 1); speed = std::round(fly.rate / digit) * digit; }
        return fly_speed_text(speed) + (fly.active && !s.fly_hint_done ? "    Wheel: speed    Shift: faster    F: focus" : "");
    }
    // The fly speed in its field and, while flying and for a moment after a change, in the view.
    void show_speed(Session& s, ui::Element& root, float dt) {
        ui::Element* field = root.find("viewport-fly-speed");
        ui::Element* note = root.find("viewport-fly-note");
        if (field == nullptr || note == nullptr) return;
        SceneView& view = scene_view(s);
        // another scene, world or amount of it: the speed that fits it, shown in the field alone
        const std::pair<bool, std::size_t> drawn{view.streamed() != nullptr, view.renderer() != nullptr ? view.renderer()->instances().size() : 0};
        if (drawn != fitted_to_) {
            fitted_to_ = drawn;
            const float before = s.fly_speed;
            fit_fly_speed(s);
            if (s.fly_speed != before && shown_speed_ == before) { shown_speed_ = s.fly_speed; field->set_text(fly_speed_text(s.fly_speed)); }
        }
        if (s.fly_speed != shown_speed_) {
            shown_speed_ = s.fly_speed;
            field->set_text(fly_speed_text(s.fly_speed));
            note_ = kNoteSeconds;
        } else if (note_ > 0) note_ -= dt;
        const bool on = view.fly.active || note_ > 0;
        if (on) if (const std::string text = fly_note(s); note->text() != text) note->set_text(text);
        if (on != note_on_) { note_on_ = on; note->set_attribute("class", on ? kNoteOn : kNoteOff); }
    }
    // The rows of the "N hidden" sign: Show for all, for what each side hid and for one entity.
    static std::vector<ui::MenuItem> hidden_menu(Session& s) {
        const auto row = [&s](std::string name, std::string text, const char* command, Value params) {
            ui::MenuItem m;
            m.name = std::move(name);
            m.text = std::move(text);
            m.run = [&s, command, params = std::move(params)] { (void)s.run(command, params); };
            return m;
        };
        const std::vector<HiddenGroup> groups = hidden_groups(s);
        std::vector<ui::MenuItem> out{row("show-all", "Show All", "view.show_all", obj({}))};
        for (std::size_t g = 0; g < groups.size(); ++g) {
            const std::string by = groups[g].by.empty() ? "You" : groups[g].by, at = std::to_string(g);
            out.push_back(ui::MenuItem::line());
            out.push_back(row("show-group-" + at, "Show " + std::to_string(groups[g].entities.size()) + " Hidden by " + by, "view.show_all", obj({{"by", Value(groups[g].by.empty() ? std::string("window") : groups[g].by)}})));
            ui::MenuItem list = row("hidden-by-" + at, "Hidden by " + by, "", obj({}));
            list.run = {};
            for (const HiddenEntity& e : groups[g].entities) {
                if (list.items.size() == kHiddenRows) {
                    ui::MenuItem more = row("hidden-more-" + at, std::to_string(groups[g].entities.size() - kHiddenRows) + " more in the Hierarchy", "", obj({}));
                    more.run = {};
                    more.enabled = false;
                    list.items.push_back(std::move(more));
                    break;
                }
                const std::string stable = scene::stable_ref_text(e.stable);
                Value shows = obj({{"stables", Value(core::json::Array{Value(stable)})}, {"on", Value(false)}});
                if (e.slot) shows.set("slot", Value(static_cast<std::int64_t>(*e.slot)));
                const std::string slot = e.slot ? std::to_string(*e.slot) : std::string();
                list.items.push_back(row("show-" + stable + (e.slot ? "-slot-" + slot : slot), "Show " + e.name + (e.slot ? ", Material Slot " + slot : slot), "view.hide", std::move(shows)));
                list.items.back().tooltip = e.document;
            }
            out.push_back(std::move(list));
        }
        return out;
    }
    static constexpr std::size_t kHiddenRows = 200;
    static constexpr float kOfferSeconds = 8.0f;
    float unmoved_for_ = 0;         // seconds the line of an undo that did nothing still stands
    std::uint64_t unmoved_seen_ = 0;
    float offer_ = 0;               // seconds the line after a Show All still offers its undo
    std::uint64_t offered_ = 0;     // the Show All it belongs to
    static constexpr float kNoteSeconds = 1.2f;
    static constexpr float kNothingSeconds = 1.0f;
    static constexpr const char* kNothingOn = "jage-viewport-note jage-viewport-nothing";
    static constexpr const char* kNothingOff = "jage-viewport-note jage-viewport-note--off";
    std::string nothing_;           // the line over a view with nothing around its camera
    bool way_back_ = false;
    float nothing_for_ = 0, nothing_looked_ = 0;
    float times_shown_ = 0;
    static constexpr const char* kNoteOn = "jage-viewport-note";
    static constexpr const char* kNoteUnmoved = "jage-viewport-note jage-viewport-note--unmoved";
    static constexpr const char* kNoteOff = "jage-viewport-note jage-viewport-note--off";
    static const char* orient_label_class(bool on, bool ortho) noexcept {
        if (!on) return "jage-orient-label jage-orient-label--off";
        return ortho ? "jage-orient-label jage-orient-label--ortho" : "jage-orient-label";
    }
    // The zone names stand as labels over the canvas where the last paint placed them; the audition's listener repaints every frame.
    void sync_zone_tags(Session& s, ui::Element& root) {
        ui::Element* canvas = root.find("viewport-canvas");
        if (canvas != nullptr && (audition_running(s) || volatile_gizmos(s) || std::exchange(audio_seen_, s.version()) != s.version())) canvas->mark_paint_dirty();
        ui::Element* tags = root.find("viewport-zone-tags");
        if (tags == nullptr) return;
        const bool same = zone_tags_.size() == shown_tags_.size() && std::equal(zone_tags_.begin(), zone_tags_.end(), shown_tags_.begin(), [](const PlacedLabel& a, const PlacedLabel& b) { return a.text == b.text && a.x == b.x && a.y == b.y && a.mix == b.mix && a.tint == b.tint; });
        if (same) return;
        if (tags->child_count() != zone_tags_.size()) {
            tags->clear_children();
            for (std::size_t i = 0; i < zone_tags_.size(); ++i) add_child(*tags, "Label", "", "jage-zone-tag").set_picking(false);
        }
        char at[32];
        for (std::size_t i = 0; i < zone_tags_.size(); ++i) {
            ui::Element& tag = *tags->child(i);
            if (tag.has_class("jage-audio-mix") != zone_tags_[i].mix)
                tag.set_attribute("class", zone_tags_[i].mix ? "jage-zone-tag jage-audio-mix" : "jage-zone-tag");
            if (zone_tags_[i].tint) {
                const auto tint = *zone_tags_[i].tint;
                std::snprintf(at, sizeof at, "#%02x%02x%02x%02x", tint & 255u, (tint >> 8) & 255u, (tint >> 16) & 255u, tint >> 24);
                tag.set_inline_property("color", at);
            } else tag.remove_inline_property("color");
            if (tag.text() != zone_tags_[i].text) tag.set_text(zone_tags_[i].text);
            std::snprintf(at, sizeof at, "%.0fpx", static_cast<double>(zone_tags_[i].x) + 6);
            tag.set_inline_property("left", at);
            std::snprintf(at, sizeof at, "%.0fpx", static_cast<double>(zone_tags_[i].y) - 16);
            tag.set_inline_property("top", at);
        }
        shown_tags_ = zone_tags_;
    }
    static std::string format_rect_dim(float value, bool pixels) {
        char buf[32];
        std::snprintf(buf, sizeof buf, pixels ? "%.1fpx" : "%.3gm", static_cast<double>(value));
        std::string shown(buf);
        if (pixels && shown.ends_with(".0px")) shown = shown.substr(0, shown.size() - 4) + "px";
        return shown;
    }
    static std::string zoom_label_2d(Session& s, float view_w_pts, float view_h_pts) {
        const float z = scene_2d_zoom_ratio(s, view_w_pts, view_h_pts, scene_view(s).scale());
        const float whole = std::round(z);
        if (whole >= 1.0f && std::fabs(z - whole) < 0.04f * whole) {
            if (static_cast<int>(whole) == 1) return "1:1";
            return std::to_string(static_cast<int>(whole)) + "x";
        }
        char buf[24];
        std::snprintf(buf, sizeof buf, "%.0f%%", static_cast<double>(z * 100.0f));
        return buf;
    }
    void sync_orient_label(Session& s, ui::Element& root) {
        if (ui::Element* m2d = root.find("viewport-2d")) {
            const char* want = s.camera.mode_2d ? "jage-seg jage-seg--on" : "jage-seg";
            if (m2d->has_class("jage-seg--on") != s.camera.mode_2d) m2d->set_attribute("class", want);
        }
        if (ui::Element* gp = root.find("viewport-game-pixels")) {
            const bool active = game_pixels_active(s);
            const char* want = active ? "jage-seg jage-seg--on" : "jage-seg";
            if (gp->has_class("jage-seg--on") != active) gp->set_attribute("class", want);
        }
        if (ui::Element* zm = root.find("viewport-2d-zoom")) {
            const ui::Element* canvas = root.find("viewport-canvas");
            const float w_pts = canvas != nullptr && canvas->box().world.width > 1.0f ? canvas->box().world.width : std::max(1.0f, static_cast<float>(scene_view(s).width()) / std::max(0.5f, scene_view(s).scale()));
            const float h_pts = canvas != nullptr && canvas->box().world.height > 1.0f ? canvas->box().world.height : std::max(1.0f, static_cast<float>(scene_view(s).height()) / std::max(0.5f, scene_view(s).scale()));
            const std::string zl = zoom_label_2d(s, w_pts, h_pts);
            if (zm->text() != zl) zm->set_text(zl);
        }
        if (s.camera.mode_2d && s.tool == "rect" && s.selection().size() == 1) {
            float sz_m[2] = {0.0f, 0.0f}, sz_px[2] = {0.0f, 0.0f};
            if (entity_rect_size_2d(s, s.primary(), sz_m, sz_px)) {
                struct Ref { const char* name; float val; bool px; };
                for (const Ref& rf : {Ref{"rect-size-w-px", sz_px[0], true}, Ref{"rect-size-h-px", sz_px[1], true}, Ref{"rect-size-w-m", sz_m[0], false}, Ref{"rect-size-h-m", sz_m[1], false}}) {
                    if (ui::Element* tf = root.find(rf.name)) {
                        if (tf->document() != nullptr && tf->document()->focused() == tf) continue;
                        const std::string want = format_rect_dim(rf.val, rf.px);
                        if (tf->text() != want) tf->set_text(want);
                    }
                }
            }
        }
        ui::Element* btn = root.find("viewport-projection");
        if (btn == nullptr) return;
        const std::string label = orientation_gizmo_label(s.camera);
        if (label != shown_orient_label_) {
            shown_orient_label_ = label;
            btn->set_text(label);
        }
        const bool orient_on = s.overlays && !s.camera.mode_2d;
        if (orient_on != shown_orient_on_ || s.camera.orthographic != shown_orient_ortho_) {
            shown_orient_on_ = orient_on;
            shown_orient_ortho_ = s.camera.orthographic;
            btn->set_attribute("class", orient_label_class(orient_on, s.camera.orthographic));
        }
    }
    // The clip preview of the primary's model (manual 14, "Clip preview"): the clip, play or pause, loop, the time, stop.
    static void build_preview(Session& s, ui::Element& bar) {
        if (s.playing() || !s.primary().valid()) return;
        SceneView& view = scene_view(s);
        std::string model, error;
        std::vector<std::pair<std::string, float>> clips;
        if (!view.model_clips(s.primary(), model, clips, error, nullptr, true)) return;
        const ClipPreview& p = view.preview();
        const bool mine = p.entity == s.primary();
        ui::Element& group = add_child(bar, "VisualElement", "preview-bar", "jage-segment");
        ui::Element& pick = add_child(group, "Dropdown", "preview-clip", "");
        std::string choices = "Preview clip";
        std::size_t selected = 0;
        for (std::size_t i = 0; i < clips.size(); ++i) { ui::append_choice(choices, clips[i].first); if (mine && clips[i].first == p.clip) selected = i + 1; }
        pick.set_attribute("choices", choices);
        pick.set_selected_index(selected);
        std::vector<std::string> names;
        for (const auto& c : clips) names.push_back(c.first);
        pick.on_change = [&s, names](ui::Element& e) { if (e.selected_index() >= 1 && e.selected_index() <= names.size()) (void)s.run("preview.clip", obj({{"clip", Value(names[e.selected_index() - 1])}, {"play", Value(true)}})); };
        if (!mine) return;
        ui::Element& play = add_icon_button(group, "preview-play", p.playing ? Icon::Pause : Icon::Play, p.playing ? "Pause the preview" : "Play the preview", "jage-seg");
        play.on_click = [&s, playing = p.playing](ui::Element&) { (void)s.run("preview.clip", obj({{"play", Value(!playing)}})); };
        ui::Element& loop = add_icon_button(group, "preview-loop", Icon::Refresh, "Loop the clip", p.loop ? "jage-seg jage-seg--on" : "jage-seg");
        loop.on_click = [&s, looping = p.loop](ui::Element&) { (void)s.run("preview.clip", obj({{"loop", Value(!looping)}})); };
        ui::Element& scrub = add_child(group, "Slider", "preview-time", "jage-field__slider");
        scrub.set_attribute("tooltip", "Time in the clip, in seconds");
        scrub.set_attribute("low", "0");
        char high[32];
        std::snprintf(high, sizeof high, "%.4f", static_cast<double>(p.duration));
        scrub.set_attribute("high", high);
        scrub.set_value(static_cast<double>(p.time));
        scrub.on_change = [&s](ui::Element& e) { (void)s.run("preview.clip", obj({{"time", Value(e.value())}, {"play", Value(false)}})); };
        ui::Element& stop = add_icon_button(group, "preview-stop", Icon::Close, "End the preview", "jage-seg");
        stop.on_click = [&s](ui::Element&) { (void)s.run("preview.stop"); };
        segment_ends(group);
    }
    struct AnnotateTool { player::annotate::Tool tool; Icon icon; const char* key; };
    static constexpr AnnotateTool kAnnotateTools[] = {{player::annotate::Tool::Pin, Icon::Annotate, "1"}, {player::annotate::Tool::Arrow, Icon::Arrow, "2"}, {player::annotate::Tool::Rect, Icon::Rect, "3"}, {player::annotate::Tool::Freehand, Icon::Freehand, "4"}};
    static std::string annotate_tool_id(player::annotate::Tool tool) { return "vp-ann-" + std::string(player::annotate::tool_name(tool)); }
    void build_annotate_bar(Session& s, ui::Element& root) {
        namespace ann = player::annotate;
        const ann::Draft& d = viewport_annotate_state(s).desk.draft;
        ui::Element& bar = add_child(root, "VisualElement", "viewport-annotate-bar", "jage-annotate-bar jage-annotate-bar--wrap");
        const auto marks_moved = [this, &s](ui::Element& e) { show_annotate(s, *panel_root(e)); };
        ui::Element& tools = add_child(bar, "VisualElement", "viewport-ann-tools", "jage-segment");
        for (const AnnotateTool& t : kAnnotateTools) {
            const std::string title(ann::tool_title(t.tool));
            ui::Element& b = add_icon_text_button(tools, annotate_tool_id(t.tool), t.icon, title, title + " (" + t.key + "): " + std::string(ann::tool_hint(t.tool)), "jage-seg");
            b.on_click = [&s, tool = t.tool, marks_moved](ui::Element& e) { viewport_annotate_state(s).desk.draft.marks.tool = tool; marks_moved(e); };
        }
        segment_ends(tools);
        ui::Element& steps = add_child(bar, "VisualElement", "viewport-ann-steps", "jage-segment");
        ui::Element& undo = add_icon_button(steps, "vp-ann-undo", Icon::Undo, "Takes the last mark back; the scene stays as it is", "jage-seg");
        undo.on_click = [&s, marks_moved](ui::Element& e) { (void)viewport_annotate_step(s, false); marks_moved(e); };
        ui::Element& redo = add_icon_button(steps, "vp-ann-redo", Icon::Redo, "Does the mark again", "jage-seg");
        redo.on_click = [&s, marks_moved](ui::Element& e) { (void)viewport_annotate_step(s, true); marks_moved(e); };
        segment_ends(steps);
        ui::Element& cat = add_child(bar, "Dropdown", "vp-ann-category");
        cat.set_attribute("choices", "look,ui,physics,audio,performance,gameplay");
        const std::vector<std::string> cats = {"look", "ui", "physics", "audio", "performance", "gameplay"};
        for (std::size_t i = 0; i < cats.size(); ++i) if (cats[i] == d.category) cat.set_selected_index(i);
        cat.on_change = [&s, cats](ui::Element& e) {
            const std::size_t idx = e.selected_index();
            if (idx < cats.size()) viewport_annotate_state(s).desk.draft.category = cats[idx];
        };
        add_child(bar, "VisualElement", "", "jage-grow");
        const auto save = [&s](bool share) {
            viewport_annotate_save(s, share, [](Session&, const std::string&, const std::string&) {});  // it tells its end itself
        };
        ui::Element& to_inbox = add_child(bar, "Button", "vp-ann-save", "", "Save to Inbox");
        to_inbox.set_attribute("tooltip", "Writes the picture and the marks into the project's annotations");
        to_inbox.on_click = [save](ui::Element&) { save(false); };
        ui::Element& share = add_child(bar, "Button", "vp-ann-share", "", "Share");
        share.set_attribute("tooltip", "Saves it and copies its path to the clipboard");
        share.on_click = [save](ui::Element&) { save(true); };
        ui::Element& discard = add_child(bar, "Button", "vp-ann-discard", "", "Discard");
        discard.set_attribute("tooltip", "Throws the marks away; Undo brings them back until a new annotation begins");
        discard.on_click = [&s](ui::Element&) { (void)viewport_annotate_discard(s); };
        ui::Element& close = add_child(bar, "Button", "vp-ann-cancel", "", "Close");
        close.set_attribute("tooltip", "Leaves the marks as a draft for the next time (Escape)");
        close.on_click = [&s](ui::Element&) { viewport_annotate_close(s); };

        ui::Element& words = add_child(root, "VisualElement", "viewport-annotate-words", "jage-annotate-bar");
        add_child(words, "Label", "", "jage-annotate-hint", "Summary");
        ui::Element& sum = add_child(words, "TextField", "vp-ann-summary", "jage-annotate-note", d.summary);
        sum.set_attribute("tooltip", "What the whole annotation is about");
        sum.on_text_changed = [&s](ui::Element& e) {  // with every key: a draft is never behind what stands in the field
            ann::DraftDesk& desk = viewport_annotate_state(s).desk;
            if (desk.draft.summary != e.text()) desk.begun();
            desk.draft.summary = std::string(ann::text_within_limit(e.text()));
        };
        add_child(words, "Label", "vp-ann-pin-badge", "jage-annotate-hint");
        ui::Element& note = add_child(words, "TextField", "vp-ann-note", "jage-annotate-note");
        note.set_attribute("tooltip", "What this mark is about");
        note.on_text_changed = [&s](ui::Element& e) {
            ann::DraftDesk& desk = viewport_annotate_state(s).desk;
            if (desk.draft.marks.set_note(e.text())) desk.begun();
        };
        ui::Element& tells = add_child(root, "VisualElement", "viewport-annotate-tells", "jage-annotate-bar jage-annotate-off");
        add_child(tells, "Label", "vp-ann-error", "jage-annotate-failed");
    }
    // Over the view, so that it neither moves nor shrinks: what was saved with the way to it, or which draft is back.
    static void build_annotate_notice(Session& s, ui::Element& stage) {
        ui::Element& box = add_child(stage, "VisualElement", "viewport-annotate-notice", "jage-viewport-note jage-annotate-notice jage-annotate-off");
        add_child(box, "Label", "vp-ann-notice", "jage-annotate-saved").set_picking(false);
        ui::Element& show = add_child(box, "Button", "vp-ann-show", "", "Show in Annotations");
        show.on_click = [&s](ui::Element&) {
            ViewportAnnotateState& a = viewport_annotate_state(s);
            a.show_id = a.saved_id;
            a.notice_left = 0;
            a.notice.clear();
            (void)s.run("window.show", obj({{"panel", Value("annotations")}}));
            s.touch("annotate");
        };
    }
    static ui::Element* panel_root(ui::Element& e) {
        ui::Element* at = &e;
        while (at->parent() != nullptr && at->find("viewport-annotate-bar") == nullptr) at = at->parent();
        return at;
    }
    // The bar and the pointer follow the marks without a rebuild, which would take the keys from a field.
    void show_annotate(Session& s, ui::Element& root) {
        namespace ann = player::annotate;
        const ViewportAnnotateState& st = viewport_annotate_state(s);
        const ann::Marks& marks = st.desk.draft.marks;
        ui::Element* canvas = root.find("viewport-canvas");
        if (canvas == nullptr) return;
        const auto text = [&](std::string_view id, const std::string& want) {
            ui::Element* e = root.find(id);
            if (e != nullptr && e->text() != want) e->set_text(want);
            return e;
        };
        (void)text("vp-ann-notice", st.notice);
        if (ui::Element* notice = root.find("viewport-annotate-notice")) notice->toggle_class("jage-annotate-off", st.notice.empty());
        if (ui::Element* show = root.find("vp-ann-show")) show->toggle_class("jage-annotate-off", st.saved_id.empty());
        if (!st.active) return;
        canvas->set_inline_property("cursor", ann::tool_cursor_style(marks.tool));
        for (const AnnotateTool& t : kAnnotateTools) if (ui::Element* b = root.find(annotate_tool_id(t.tool))) b->toggle_class("jage-mode--on", marks.tool == t.tool);
        const ann::Pin* pin = marks.selected_pin();
        std::string badge(ann::tool_hint(marks.tool));
        if (pin != nullptr) {
            badge = "Note of pin " + std::to_string(pin->number);
            if (pin->pick_3d.has_value() && pin->pick_3d->hit && !pin->pick_3d->entity_name.empty()) badge += " on " + pin->pick_3d->entity_name;
        }
        const std::string* selected = marks.selected_note();
        if (selected && !pin) badge = "Note of stroke " + std::to_string(marks.selected().index + 1);
        (void)text("vp-ann-pin-badge", badge);
        if (ui::Element* note = text("vp-ann-note", selected ? *selected : std::string())) note->set_enabled(selected != nullptr);
        (void)text("vp-ann-summary", st.desk.draft.summary);
        for (const char* id : {"vp-ann-save", "vp-ann-share"}) if (ui::Element* b = root.find(id)) b->set_enabled(!st.saving);
        (void)text("vp-ann-error", st.error);
        if (ui::Element* tells = root.find("viewport-annotate-tells")) tells->toggle_class("jage-annotate-off", st.error.empty());
        if (std::exchange(marks_shown_, marks.revision() + st.desk.revision) != marks.revision() + st.desk.revision || marks.selected() != mark_shown_) {
            mark_shown_ = marks.selected();
            canvas->mark_paint_dirty();
        }
    }
    // The picture was taken with the camera as it stood: marks belong to it, not to what moves behind.
    void annotate_pointer(Session& s, ui::Element& canvas, const ui::PointerEventRef& ev) {
        namespace ann = player::annotate;
        ViewportAnnotateState& st = viewport_annotate_state(s);
        ann::Draft& d = st.desk.draft;
        if (d.picture == nullptr) return;
        const ui::Rect r = ann::fit_picture(canvas.box().world, d.info.image.width, d.info.image.height);
        const float u = (ev.x - r.x) / std::max(1.0f, r.width), v = (ev.y - r.y) / std::max(1.0f, r.height);
        if (ev.kind == "down" && ev.button == 1) {
            if (!r.contains(ev.x, ev.y)) return;
            st.placed = d.marks.press(u, v, r.width, r.height, viewport_annotate_pick(s)) == ann::Marks::Pressed::Placed;
            if (st.placed) st.desk.begun();
        } else if (ev.kind == "move") {
            if (!d.marks.drag(u, v, r.width, r.height)) return;
        } else if (ev.kind == "up") {
            const std::size_t before = d.marks.count();
            (void)d.marks.release(u, v, r.width, r.height, viewport_annotate_pick(s));
            if (d.marks.count() != before) st.desk.begun();
        } else if (ev.kind == "cancel") {
            (void)d.marks.cancel_drag();
        } else {
            return;
        }
        canvas.mark_paint_dirty();
        ui::Element* root = panel_root(canvas);
        show_annotate(s, *root);
        if (ev.kind == "up" && std::exchange(st.placed, false) && canvas.document() != nullptr) canvas.document()->focus(root->find("vp-ann-note"));
    }
    // A labelled slider of the terrain bars. `set` takes its position and gives back the value it shows; a panel built again would take the slider from the pointer.
    template <typename Set>
    static void brush_slider(ui::Element& in, const std::string& name, const char* title, double low, double high, double at, Set set) {
        ui::Element& bar = add_child(in, "VisualElement", "", "jage-annotate-item");  // a wrapped bar keeps the parts together
        add_child(bar, "Label", "", "jage-meta", title);
        ui::Element& e = add_child(bar, "Slider", name, "jage-field__slider");
        char text[32];
        std::snprintf(text, sizeof text, "%.3f", low);
        e.set_attribute("low", text);
        std::snprintf(text, sizeof text, "%.3f", high);
        e.set_attribute("high", text);
        e.set_value(std::clamp(at, low, high));
        const auto shown = [](double v) { char t[32]; std::snprintf(t, sizeof t, v < 10 ? "%.2f" : "%.0f", v); return std::string(t); };
        ui::Element* label = &add_child(bar, "Label", name + "-value", "jage-meta", shown(set(at)));
        e.on_change = [set, shown, label](ui::Element& moved) { label->set_text(shown(set(moved.value()))); };
    }
    template <typename Set>
    static void terrain_slider(ui::Element& in, const char* key, const char* title, double low, double high, double at, Set set) { brush_slider(in, std::string("terrain-") + key, title, low, high, at, set); }
    // A scene tool's bar: the brush, its presets, and what the tool is doing.
    static void build_scene_tool_bar(Session& s, const SceneTools::Tool& tool, ui::Element& root) {
        SceneToolBrush* brush = &scene_tools(s).brush;
        ui::Element& bar = add_child(root, "VisualElement", "viewport-scene-tool-bar", "jage-annotate-bar jage-annotate-bar--wrap");
        ui::Element& title = add_child(bar, "Label", "scene-tool-title", "jage-meta", tool.info.title);
        title.set_attribute("tooltip", "Drag over a surface to make an object; Shift adds to the selected one, Ctrl or Command erases in it");
        // widths by their square root: a small brush is set as finely as a wide one
        brush_slider(bar, "scene-tool-radius", "Radius m", 0.1, 8, std::sqrt(static_cast<double>(brush->radius)), [brush](double v) { brush->radius = static_cast<float>(std::clamp(v * v, 0.01, 64.0)); return v * v; });
        brush_slider(bar, "scene-tool-density", "Density", 0, 4, static_cast<double>(brush->density), [brush](double v) { brush->density = static_cast<float>(v); return v; });
        ui::Element& erase = add_child(bar, "Button", "scene-tool-erase", brush->erase ? "jage-seg--on" : "", "Erase");
        erase.set_attribute("tooltip", "Strokes erase in the selected object, as with Ctrl or Command held");
        erase.on_click = [&s](ui::Element&) { (void)s.run("tool.scene", obj({{"erase", Value(!scene_tools(s).brush.erase)}})); };
        const std::vector<std::string> presets = scene_tool_presets(s, tool.info.type);
        if (!presets.empty()) {
            std::string choices = "Presets";
            for (const std::string& p : presets) choices += "," + p;
            ui::Element& choose = add_child(bar, "Dropdown", "scene-tool-presets");
            choose.set_attribute("choices", choices);
            choose.set_selected_index(0);
            choose.set_attribute("tooltip", "Takes a preset for the selected object and the next one");
            choose.on_change = [&s, presets](ui::Element& e) { if (const std::size_t i = e.selected_index(); i > 0 && i <= presets.size()) (void)s.run("tool.preset", obj({{"name", Value(presets[i - 1])}})); };
        }
        ui::Element& item = add_child(bar, "VisualElement", "", "jage-annotate-item");
        ui::Element* name = &add_child(item, "TextField", "scene-tool-preset-name");
        name->set_attribute("placeholder", "Preset name");
        ui::Element& save = add_child(item, "Button", "scene-tool-preset-save", "", "Save Preset");
        save.set_attribute("tooltip", "Writes the selected object's settings, else the next one's, and the brush under this name");
        save.on_click = [&s, name](ui::Element&) { if (!name->text().empty()) (void)s.run("tool.preset", obj({{"name", Value(std::string(name->text()))}, {"save", Value(true)}})); };
        if (scene_tools(s).outdated()) {
            ui::Element& again = add_child(bar, "Button", "scene-tool-again", "jage-seg--on", "Grow Again");
            again.set_attribute("tooltip", "The selected object's meshes are of other settings or of another version of the tool");
            again.on_click = [&s](ui::Element&) { scene_tools(s).grow_again(); };
        }
        add_child(bar, "Label", "scene-tool-status", "jage-meta", scene_tools(s).status());
    }
    // The terrain brush (manual 14, "Terrain tool"): the brush, radius, strength, falloff and flatten's height.
    static bool spline_selected(Session& s) {
        const OpenDocument* d = s.active();
        const scene::Entity* e = d != nullptr && !s.playing() ? d->doc->find(s.primary()) : nullptr;
        return e != nullptr && e->components.contains("Spline");
    }
    // The spline tool's bar: the selected points, their width and roll, the spline's tension, ground following, drop and delete.
    static void build_spline_bar(Session& s, ui::Element& root) {
        SplineToolValues v;
        if (!spline_tool_values(s, v)) return;
        const std::vector<std::size_t> points = spline_tool_points(s);
        ui::Element& bar = add_child(root, "VisualElement", "viewport-spline-bar", "jage-annotate-bar jage-annotate-bar--wrap");
        const std::string what = points.empty() ? std::to_string(v.points) + " points: click one, click the curve to insert, Ctrl-click to append"
                                 : points.size() == 1 ? "Point " + std::to_string(points.front()) + " of " + std::to_string(v.points) : std::to_string(points.size()) + " of " + std::to_string(v.points) + " points";
        add_child(bar, "Label", "spline-points", "jage-meta", what);
        Array ids;
        for (const std::size_t i : points) ids.emplace_back(Value(static_cast<std::int64_t>(i)));
        const Value indices(std::move(ids));
        const auto field = [&](const char* name, const char* label, double value, const char* tooltip, auto run) {
            char text[32];
            std::snprintf(text, sizeof text, "%.2f", value);
            ui::Element& item = add_child(bar, "VisualElement", "", "jage-annotate-item");
            add_child(item, "Label", "", "jage-meta", label);
            ui::Element& f = add_child(item, "TextField", name, "", text);
            f.set_attribute("tooltip", tooltip);
            f.on_change = [run, before = std::string(text)](ui::Element& e) { if (!run(std::strtod(e.text().c_str(), nullptr))) e.set_text(before); };
        };
        if (!points.empty() && v.sweep) {
            field("spline-width", "Width m", v.width, command_tooltip("spline.point.width").c_str(), [&s, indices](double w) { return s.run("spline.point.width", obj({{"indices", indices}, {"width", Value(w)}})).ok; });
            field("spline-roll", "Roll deg", v.roll, command_tooltip("spline.point.roll").c_str(), [&s, indices](double r) { return s.run("spline.point.roll", obj({{"indices", indices}, {"roll", Value(r)}})).ok; });
        }
        if (!points.empty() && v.corridor) {
            const auto set = [&s, indices](const char* key) { return [&s, indices, key](double x) { return std::isfinite(x) && s.run("spline.corridor.point", obj({{"indices", indices}, {key, Value(x)}})).ok; }; };
            field("spline-bed", "Bed m", v.bed, "The corridor's bed at the point: its full width", set("width"));
            if (v.carves) field("spline-depth", "Depth m", v.depth, "The bed below (Carve) or above (Raise) the curve at the point", set("depth"));
            field("spline-bank", "Bank m", v.bank, "The bank on each side of the bed at the point", set("shoulder"));
            if (v.carves) field("spline-bowl", "Round", v.bowl, "The bed's cross section at the point: 0 flat, 1 round", set("bowl"));
            ui::Element& fall = add_child(bar, "Button", "spline-corridor-drop", v.drop ? "jage-seg--on" : "", "Step");
            fall.set_attribute("tooltip", "A sudden drop of the bed halfway to the next point, level on both sides");
            fall.on_click = [set, on = v.drop](ui::Element&) { (void)set("drop")(on ? 0 : 1); };
        }
        const auto* entity = s.active()->doc->find(s.primary());
        if (entity && entity->components.contains("EnvironmentRegion")) {
            const Value* blend = entity->components.at("EnvironmentRegion").find("blend");
            field("spline-blend", "Blend m", blend ? blend->as_double() : 32, "Width of the transition across the region boundary",
                  [&s](double value) { return std::isfinite(value) && s.run("region.set", obj({{"blend", Value(value)}})).ok; });
        } else {
            field("spline-tension", "Tension", v.tension, "The spline's tension: 0.5 is Catmull-Rom, 0 straight chords; one value for the whole curve",
                  [&s](double t) { return std::isfinite(t) && t >= 0 && t <= 1 && s.run("property.set", obj({{"id", Value(s.primary().str())}, {"type", Value("Spline")}, {"field", Value("tension")}, {"value", Value(t)}})).ok; });
        }
        ui::Element& ground = add_child(bar, "Button", "spline-ground", spline_tool_ground(s) ? "jage-seg--on" : "", "Ground");
        ground.set_attribute("tooltip", "Moved points follow the surface below them");
        ground.on_click = [&s](ui::Element&) { (void)s.run("tool.spline", obj({{"ground", Value(!spline_tool_ground(s))}})); };
        if (points.empty()) return;
        ui::Element& drop = add_child(bar, "Button", "spline-drop", "", "Drop");
        drop.set_attribute("tooltip", command_tooltip("spline.point.drop"));
        drop.on_click = [&s](ui::Element&) { (void)spline_tool_drop(s); };
        ui::Element& remove = add_child(bar, "Button", "spline-remove", "", "Delete");
        remove.set_attribute("tooltip", command_tooltip("spline.point.remove"));
        remove.on_click = [&s](ui::Element&) { (void)spline_tool_remove(s); };
    }
    static void build_terrain_bar(Session& s, ui::Element& root) {
        const TerrainBrush& b = terrain_brush(s);
        const std::size_t kind = static_cast<std::size_t>(b.brush);
        ui::Element& bar = add_child(root, "VisualElement", "viewport-terrain-bar", "jage-annotate-bar jage-annotate-bar--wrap");
        ui::Element& brushes = add_child(bar, "VisualElement", "terrain-brushes", "jage-segment");
        constexpr const char* kTitles[] = {"Raise", "Lower", "Smooth", "Flatten", "Ramp", "Noise", "Stamp", "Restore", "Paint", "Hole"};
        for (std::size_t i = 0; i < kTerrainBrushNames.size(); ++i) {
            if (!terrain_drag_brush(static_cast<terrain::Brush>(i))) continue;
            ui::Element& e = add_child(brushes, "Button", "terrain-brush-" + std::string(kTerrainBrushNames[i]), i == kind ? "jage-seg jage-seg--on" : "jage-seg", kTitles[i]);
            e.on_click = [&s, i](ui::Element&) { (void)s.run("terrain.brush", obj({{"brush", Value(std::string(kTerrainBrushNames[i]))}})); };
        }
        segment_ends(brushes);
        TerrainBrush* brush = &terrain_brush(s);
        // widths by their square root: a small brush is set as finely as a wide one
        if (!b.region() && !b.copy.active) terrain_slider(bar, "radius", "Radius m", 0.7071, 16, std::sqrt(static_cast<double>(b.radius)), [brush](double v) { brush->radius = static_cast<float>(std::clamp(v * v, 0.5, 1024.0)); return v * v; });
        const TerrainOutline& o = b.outline;
        if (b.brush != terrain::Brush::Paint && b.brush != terrain::Brush::Hole) {
            ui::Element& region = add_child(bar, "Button", "terrain-outline-draw", o.drawing ? "jage-seg--on" : "", "Region");
            region.set_attribute("tooltip", "Fill a drawn region with the brush instead of painting");
            region.on_click = [&s](ui::Element&) { (void)s.run("terrain.outline", obj({{"drawing", Value(!terrain_brush(s).outline.drawing)}})); };
        }
        if (b.copy.active) { build_copy_bar(s, root); return; }
        if (b.region()) build_outline_bar(s, root);
        const bool metres = b.brush == terrain::Brush::Raise || b.brush == terrain::Brush::Lower || b.brush == terrain::Brush::Noise;
        const bool full = b.region() && (b.brush == terrain::Brush::Flatten || b.brush == terrain::Brush::Restore);  // a region takes them whole
        if (!full) terrain_slider(bar, "strength", !metres ? "Strength" : b.region() ? "Metres" : "Strength m/s", 0, metres ? 50 : 1, static_cast<double>(b.strength[kind]), [brush, kind](double v) { brush->strength[kind] = static_cast<float>(v); return v; });
        if (b.brush == terrain::Brush::Noise)
            terrain_slider(bar, "scale", "Scale m", 1, 16, std::sqrt(static_cast<double>(b.noise_scale)), [brush](double v) { brush->noise_scale = static_cast<float>(v * v); return v * v; });
        ui::Element& falloff = add_child(bar, "Dropdown", "terrain-falloff");
        falloff.set_attribute("choices", "constant,linear,smooth");
        falloff.set_selected_index(static_cast<std::size_t>(b.falloff));
        falloff.on_change = [&s](ui::Element& e) { if (e.selected_index() < kTerrainFalloffNames.size()) (void)s.run("terrain.brush", obj({{"falloff", Value(std::string(kTerrainFalloffNames[e.selected_index()]))}})); };
        if (b.brush == terrain::Brush::Paint) {
            const std::string name = terrain_layer_name(s, terrain_layer_choice(s).layer);
            ui::Element& layer = add_child(bar, "Button", "terrain-paint-layer", "", name.empty() ? "Choose a layer" : name);
            layer.set_attribute("tooltip", "The layer the brush paints; opens the Terrain panel");
            layer.on_click = [&s](ui::Element&) { (void)s.run("window.show", obj({{"panel", Value("terrain")}})); };
        }
        if (b.brush != terrain::Brush::Flatten || (o.drawing && o.plane)) return;
        ui::Element& ground = add_child(bar, "Button", "terrain-height-ground", b.height_from_ground ? "jage-seg--on" : "", "Ground");
        ground.on_click = [&s](ui::Element&) { (void)s.run("terrain.brush", obj({{"height_from_ground", Value(!terrain_brush(s).height_from_ground)}})); };
        if (b.height_from_ground) return;
        char text[32];
        std::snprintf(text, sizeof text, "%.2f", static_cast<double>(b.height));
        ui::Element& item = add_child(bar, "VisualElement", "", "jage-annotate-item");
        ui::Element& hlbl = add_child(item, "Label", "", "jage-meta", "Height m");
        hlbl.set_picking(true);
        ui::Element& height = add_child(item, "TextField", "terrain-height", "", text);
        height.set_attribute("is-delayed", "true");
        struct HeightScrub { bool active = false; float last_x = 0; double value = 0; };
        auto hscrub = std::make_shared<HeightScrub>();
        hlbl.on_pointer = [&s, hscrub, &height](ui::Element&, const ui::PointerEventRef& ev) {
            if (ev.kind == "down") { *hscrub = {true, ev.x, static_cast<double>(terrain_brush(s).height)}; return; }
            if (ev.kind == "up" || ev.kind == "cancel") { hscrub->active = false; return; }
            if (ev.kind == "move" && hscrub->active) {
                hscrub->value = std::clamp(hscrub->value + static_cast<double>(ev.x - hscrub->last_x) * (ev.shift ? 1.0 : 0.1), -1e9, 1e9);
                hscrub->last_x = ev.x;
                terrain_brush(s).height = static_cast<float>(hscrub->value);
                char buf[32];
                std::snprintf(buf, sizeof buf, "%.2f", hscrub->value);
                height.set_text(buf);
            }
        };
        height.on_change = [&s](ui::Element& e) {
            double v = 0;
            if (ui::eval_number_expression(e.text(), static_cast<double>(terrain_brush(s).height), v)) terrain_brush(s).height = static_cast<float>(std::clamp(v, -1e9, 1e9));
        };
    }
    // A region's own fields: the edge's falloff, flatten's side and plane, smooth's passes, the steps back and the confirmation.
    static void build_outline_bar(Session& s, ui::Element& root) {
        const TerrainBrush& b = terrain_brush(s);
        const TerrainOutline& o = b.outline;
        ui::Element& bar = add_child(root, "VisualElement", "viewport-outline-bar", "jage-annotate-bar");
        TerrainOutline* set = &terrain_brush(s).outline;
        terrain_slider(bar, "falloff-in", "Falloff in m", 0, 64, static_cast<double>(o.falloff_in), [set](double v) { set->falloff_in = static_cast<float>(v); return v; });
        terrain_slider(bar, "falloff-out", "Falloff out m", 0, 64, static_cast<double>(o.falloff_out), [set](double v) { set->falloff_out = static_cast<float>(v); return v; });
        if (b.brush == terrain::Brush::Smooth)
            terrain_slider(bar, "passes", "Passes", 1, 64, static_cast<double>(o.passes), [set](double v) { set->passes = core::saturate_cast<std::uint32_t>(std::round(v)); return std::round(v); });
        if (b.brush == terrain::Brush::Flatten) {
            static constexpr const char* kModes[] = {"both", "cut", "fill"};
            ui::Element& mode = add_child(bar, "Dropdown", "terrain-outline-mode");
            mode.set_attribute("choices", "Both,Cut,Fill");
            mode.set_selected_index(static_cast<std::size_t>(o.mode));
            mode.on_change = [&s](ui::Element& e) { if (e.selected_index() < std::size(kModes)) (void)s.run("terrain.outline", obj({{"mode", Value(std::string(kModes[e.selected_index()]))}})); };
            ui::Element& plane = add_child(bar, "Button", "terrain-outline-plane", o.plane ? "jage-seg--on" : "", "Plane");
            plane.on_click = [&s](ui::Element&) { (void)s.run("terrain.outline", obj({{"plane", Value(!terrain_brush(s).outline.plane)}})); };
        }
        if (o.empty()) { add_child(bar, "Label", "", "jage-meta", "Click corners or draw a lasso; the first ring is the outline, the next are holes"); return; }
        ui::Element& clear = add_child(bar, "Button", "terrain-outline-clear", "", "Clear");
        clear.on_click = [&s](ui::Element&) { (void)s.run("terrain.outline", obj({{"clear", Value(true)}})); };
        ui::Element& copy = add_child(bar, "Button", "terrain-outline-copy", "", "Copy");
        copy.set_attribute("tooltip", "Moves and turns a copy of the outlined ground on the gizmo; Enter lays it down");
        copy.on_click = [&s](ui::Element&) { copy_run(s, "active", Value(true)); };
        ui::Element& apply = add_child(bar, "Button", "terrain-outline-apply", "", "Apply");
        apply.on_click = [&s](ui::Element&) { (void)s.run("terrain.outline.apply"); };
        if (!o.issue.empty()) add_child(bar, "Label", "terrain-outline-issue", "jage-meta", o.issue);
    }
    // A refused step, such as a copy without an outline, says why in the view.
    static void copy_run(Session& s, const char* key, Value value) {
        if (const CommandResult r = s.run("terrain.copy.mode", obj({{key, std::move(value)}})); !r.ok) s.note_in_view(r.error);
    }
    // The pose and the parts of a copy that stands on the gizmo.
    static void build_copy_bar(Session& s, ui::Element& root) {
        TerrainCopyMode* c = &terrain_brush(s).copy;
        ui::Element& bar = add_child(root, "VisualElement", "viewport-copy-bar", "jage-annotate-bar jage-annotate-bar--wrap");
        const auto placed = [&s](auto set) { return [&s, set](double v) { set(v); if (TerrainEditing* t = scene_view(s).terrain_editing(); t != nullptr) t->copy_place(); return v; }; };
        terrain_slider(bar, "copy-angle", "Angle", -180, 180, c->spec.angle, placed([c](double v) { c->spec.angle = v; }));
        terrain_slider(bar, "copy-scale", "Scale", 0.25, 4, c->spec.scale, placed([c](double v) { c->spec.scale = v; }));
        terrain_slider(bar, "copy-falloff", "Falloff m", 0, 64, static_cast<double>(c->spec.falloff), [c](double v) { c->spec.falloff = static_cast<float>(v); return v; });
        ui::Element& fit = add_child(bar, "Button", "terrain-copy-fit", c->spec.fit_edge ? "jage-seg--on" : "", "Fit Edge");
        fit.set_attribute("tooltip", "Raises or lowers the copy until its edge stands on the ground there, in the mean");
        fit.on_click = [&s](ui::Element&) { copy_run(s, "fit_edge", Value(!terrain_brush(s).copy.spec.fit_edge)); };
        const auto pick = [&s, &bar](const char* name, const char* choices, const char* key, std::span<const std::string_view> names, std::size_t now) {
            ui::Element& e = add_child(bar, "Dropdown", name);
            e.set_attribute("choices", choices);
            e.set_selected_index(now);
            e.on_change = [&s, key, names](ui::Element& chosen) { if (chosen.selected_index() < names.size()) copy_run(s, key, Value(std::string(names[chosen.selected_index()]))); };
        };
        pick("terrain-copy-blend", "Replace,Add,Min,Max", "blend", kTerrainCopyBlendNames, static_cast<std::size_t>(c->spec.blend));
        ui::Element& parts = add_child(bar, "VisualElement", "terrain-copy-parts", "jage-segment");
        const auto part = [&s, &parts](const char* name, const char* title, const char* key, bool on) {
            ui::Element& e = add_child(parts, "Button", name, on ? "jage-seg jage-seg--on" : "jage-seg", title);
            e.on_click = [&s, key, on](ui::Element&) { copy_run(s, key, Value(!on)); };
        };
        part("terrain-copy-heights", "Heights", "heights", c->spec.heights);
        part("terrain-copy-paint", "Paint", "paint", c->spec.paint);
        part("terrain-copy-holes", "Holes", "holes", c->spec.holes);
        segment_ends(parts);
        pick("terrain-copy-objects", "No objects,Copy objects,Move objects", "objects", kTerrainCopyObjectNames, static_cast<std::size_t>(c->objects));
        ui::Element& cancel = add_child(bar, "Button", "terrain-copy-cancel", "", "Cancel");
        cancel.on_click = [&s](ui::Element&) { copy_run(s, "active", Value(false)); };
        ui::Element& apply = add_child(bar, "Button", "terrain-copy-apply", "", "Apply");
        apply.on_click = [&s](ui::Element&) { if (const CommandResult r = s.run("terrain.copy.apply"); !r.ok) s.note_in_view(r.error); };
        if (!c->issue.empty()) add_child(bar, "Label", "terrain-copy-issue", "jage-meta", c->issue);
    }
    // The outline over the ground: its rings, the edge the check refused in red, the ring being drawn with a line to the pointer; a copy's
    // outline at its place on the gizmo, the source behind it.
    static void paint_outline(Session& s, ui::DrawList& out, const Projector& pr, const ui::Rect& view) {
        const TerrainBrush& b = terrain_brush(s);
        const TerrainOutline& o = b.outline;
        const TerrainEditing* editing = scene_view(s).terrain_editing();
        if (s.tool != "terrain" || !(b.region() || b.copy.active) || editing == nullptr) return;
        const auto line = [&](const TerrainPoint& p, const TerrainPoint& q, float width, const ui::Color& c) {
            float ax, ay, bx, by;
            if (pr.segment(p.x, p.y, p.z, q.x, q.y, q.z, ax, ay, bx, by)) out.line(ax, ay, bx, by, width, c);
        };
        const ui::Color edge = ui::Color::rgba(0.35f, 0.75f, 1, 0.95f), hole = ui::Color::rgba(0.95f, 0.65f, 0.25f, 0.95f), wrong = ui::Color::rgba(1, 0.3f, 0.25f, 1), open = ui::Color::rgba(1, 0.85f, 0.35f, 0.95f);
        const auto rings = [&](const std::vector<TerrainRing>& all, int issue, float alpha) {
            for (std::size_t r = 0; r < all.size(); ++r) {
                const bool bad = static_cast<int>(r) == issue;
                ui::Color c = bad ? wrong : r == 0 ? edge : hole;
                c.a *= alpha;
                const std::vector<TerrainPoint>& d = all[r].drape;
                for (std::size_t i = 1; i < d.size(); ++i) line(d[i - 1], d[i], bad ? 3.0f : 2.0f, c);
            }
        };
        rings(o.rings, o.issue_ring, b.copy.active ? 0.4f : 1.0f);
        if (b.copy.active) {
            rings(b.copy.preview, -1, 1);
            paint_gizmo(s, editing->copy_gizmo(view.height), out, view, b.copy.handle != GizmoHandle::None ? b.copy.handle : b.copy.hot);
            return;
        }
        const std::vector<TerrainPoint>& d = o.open.drape;
        for (std::size_t i = 1; i < d.size(); ++i) line(d[i - 1], d[i], 2, open);
        if (!d.empty() && b.hover) line(d.back(), b.at, 1, open);
        float x, y, depth;
        const float radii[4] = {3, 3, 3, 3};
        if (!d.empty() && pr.project(d.front().x, d.front().y, d.front().z, x, y, depth)) out.rect(ui::Rect{x - 3, y - 3, 6, 6}, open, radii);
    }
    // The brush on the ground: its radius, and the ring where half its strength is left.
    static void paint_terrain_cursor(Session& s, ui::DrawList& out, const Projector& pr) {
        const TerrainBrush& b = terrain_brush(s);
        const TerrainEditing* editing = scene_view(s).terrain_editing();
        if (s.tool != "terrain" || !b.hover || editing == nullptr || b.region() || b.copy.active) return;
        constexpr int kSegments = 72;
        const auto ring = [&](float radius, float width, const ui::Color& color) {
            float last[3] = {0, 0, 0};
            bool have = false;
            for (int i = 0; i <= kSegments; ++i) {
                const float a = 6.2831853f * static_cast<float>(i) / kSegments;
                float p[3] = {b.at.x + std::cos(a) * radius, 0, b.at.z + std::sin(a) * radius};
                const bool hit = editing->ground_height(p[0], p[2], p[1]);
                float ax, ay, bx, by;
                if (hit && have && pr.segment(last[0], last[1], last[2], p[0], p[1], p[2], ax, ay, bx, by)) out.line(ax, ay, bx, by, width, color);
                have = hit;
                for (int k = 0; k < 3; ++k) last[k] = p[k];
            }
        };
        const ui::Color edge = ui::Color::rgba(0.35f, 0.75f, 1, 0.95f);
        ring(b.radius, 2, edge);
        if (b.falloff != terrain::Falloff::Constant) ring(b.radius * 0.5f, 1, ui::Color::rgba(0.35f, 0.75f, 1, 0.55f));
        float x, y, depth;
        if (!pr.project(b.at.x, b.at.y, b.at.z, x, y, depth)) return;
        const float radii[4] = {2.5f, 2.5f, 2.5f, 2.5f};
        out.rect(ui::Rect{x - 2.5f, y - 2.5f, 5, 5}, edge, radii);
    }
    // the entity under a canvas point: a light, camera or empty marker within 10 points, else what the scene view drew there
    [[nodiscard]] scene::LocalId pick_entity(Session& s, const ui::Rect& r, float x, float y) const {
        if (s.active() == nullptr) return {};
        const std::vector<scene::LocalId> marks = pick_markers(s, r.width, r.height, x - r.x, y - r.y, 0, 0, 10);
        if (!marks.empty()) return marks.front();
        SceneView& v = scene_view(s);
        std::vector<scene::LocalId> hits;
        std::string error;
        const float k = v.scale();
        if (!v.pick(static_cast<std::uint32_t>(std::max(0.0f, (x - r.x) * k)), static_cast<std::uint32_t>(std::max(0.0f, (y - r.y) * k)), 1, 1, hits, error, false, true) || hits.empty()) return {};
        return hits.front();
    }
private:
    static void position_of(Session& s, const scene::Document& doc, scene::LocalId id, float& x, float& y, float& z) { float p[3]; entity_position(s, doc, id, p); x = p[0]; y = p[1]; z = p[2]; }
    static std::string status(Session& s) { char buf[128]; std::snprintf(buf, sizeof buf, "cam %.1f %.1f %.1f", static_cast<double>(s.camera.x), static_cast<double>(s.camera.y), static_cast<double>(s.camera.z)); return buf; }
    // The scene view's frame under the overlays: lights, cameras and empties as markers, the editing helpers, the gizmo and the marquee.
    void paint(Session& s, ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        out.rect(r, ui::Color::rgba(0.11f, 0.12f, 0.13f, 1));
        SceneView& view = scene_view(s);
        view.want(r.width, r.height);
        const bool scene = view.available();
        const Camera ec = effective_scene_camera(s, r.width, r.height);
        Projector pr{r.x + r.width / 2, r.y + r.height / 2, r.width, r.height, ec};
        out.push_clip(r);
        if (scene && viewport_annotate_state(s).active && viewport_annotate_shows_picture(s)) {
            paint_annotation(s, out, r);
            out.pop_clip();
            return;
        }
        if (scene) {
            out.image(r, ui::TextureRef{kViewportImageKey, view.width(), view.height()}, ui::Color::rgba(1, 1, 1, 1));
        } else if (!s.camera.mode_2d) {
            // without a graphics backend: the grid follows the active view plane (XZ, XY or YZ)
            const int plane = camera_grid_plane(s.camera);
            const std::array<float, 3> gcol = user_preferences(s).grid;
            const ui::Color minor = ui::Color::rgba(
                std::clamp(gcol[0] * (0.25f / 0.75f), 0.0f, 1.0f),
                std::clamp(gcol[1] * (0.26f / 0.75f), 0.0f, 1.0f),
                std::clamp(gcol[2] * (0.28f / 0.75f), 0.0f, 1.0f), 1);
            const ui::Color cx_col = ui::Color::rgba(0.75f, 0.28f, 0.28f, 1);
            const ui::Color cy_col = ui::Color::rgba(0.32f, 0.72f, 0.34f, 1);
            const ui::Color cz_col = ui::Color::rgba(0.28f, 0.52f, 0.90f, 1);
            for (int i = -10; i <= 10; ++i) {
                const float f = static_cast<float>(i);
                float ax, ay, bx, by;
                if (plane == 1) {
                    if (pr.segment(f, -10, 0, f, 10, 0, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cy_col : minor);
                    if (pr.segment(-10, f, 0, 10, f, 0, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cx_col : minor);
                } else if (plane == 2) {
                    if (pr.segment(0, -10, f, 0, 10, f, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cy_col : minor);
                    if (pr.segment(0, f, -10, 0, f, 10, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cz_col : minor);
                } else {
                    if (pr.segment(f, 0, -10, f, 0, 10, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cz_col : minor);
                    if (pr.segment(-10, 0, f, 10, 0, f, ax, ay, bx, by)) out.line(ax, ay, bx, by, 1, i == 0 ? cx_col : minor);
                }
            }
        }
        OpenDocument* d = s.active();
        const scene::Document* doc = s.playing() ? s.play_document() : (d != nullptr ? d->doc.get() : nullptr);
        std::vector<OverlayMark> marks;
        Aids aids{out, pr, static_cast<float>(view.width()) / std::max(1.0f, r.width), scene ? &marks : nullptr};
        if (!scene) paint_csg(s, out, pr);
        if (d && doc && !s.playing() && d->hull_preview) {
            const auto& preview = *d->hull_preview;
            const auto* entity = doc->find(preview.entity);
            if (entity && entity->stable == preview.stable) {
                const auto m = document_matrix(s, *doc, preview.entity);
                for (std::size_t k = 1; k < preview.lines.size(); k += 2) {
                    const auto a = m.transform_point(preview.lines[k - 1]), b = m.transform_point(preview.lines[k]);
                    const float from[] = {a.x, a.y, a.z}, to[] = {b.x, b.y, b.z};
                    aids.line(from, to, 1.5f, ui::Color::rgba(0.12f, 0.9f, 1.0f, 1.0f), true);
                }
            }
        }
        paint_chunks(s, aids);
        if (doc != nullptr) {
            paint_navmesh(s, aids, *doc);
            paint_traversal(s, aids);
        }
        for (const RewindLine& l : rewind_lines(s)) {
            const float a[3] = {l.a.x, l.a.y, l.a.z}, b[3] = {l.b.x, l.b.y, l.b.z};
            aids.line(a, b, l.width, l.color, true);
        }
        if (scene) view.set_overlay(std::move(marks), view.width(), view.height());
        paint_scene_2d_overlay(s, out, r);
        paint_gizmo_batches(s, out, r, scene, zone_tags_, field_drag_.empty() ? field_hot_ : field_drag_);
        paint_gizmo(s, gizmo_frame(s, r.width, r.height, gizmo_handle_ != GizmoHandle::None), out, r, gizmo_handle_ != GizmoHandle::None ? gizmo_handle_ : hot_);
        if (view.vertex_snap || gizmo_handle_ == GizmoHandle::Vertex) paint_vertices(s, out, pr, r);
        if (s.tool == "spline") paint_spline_tool(s, out, r);
        scene_tools(s).paint(out, r);
        if (ViewTools* own = find_view_tools(s)) own->paint(out, r);
        if (ObjectBrush* const brush = find_object_brush(s)) brush->paint(out, r);
        if (marquee_) {
            const ui::Rect m{std::min(down_x_, last_x_), std::min(down_y_, last_y_), std::fabs(last_x_ - down_x_), std::fabs(last_y_ - down_y_)};
            out.rect(m, ui::Color::rgba(0.35f, 0.55f, 0.95f, 0.15f));
            const float w[4] = {1, 1, 1, 1};
            out.border(m, ui::Color::rgba(0.45f, 0.65f, 1, 0.9f), w, nullptr);
        }
        paint_terrain_cursor(s, out, pr);
        paint_outline(s, out, pr, r);
        drop_.paint(s, out, r);
        if (s.overlays && !s.camera.mode_2d) paint_orientation_gizmo(s.camera, r, out, orient_hot_);
        if (viewport_annotate_state(s).active) paint_annotation(s, out, r);
        out.pop_clip();
    }
    // The marks over their picture; without a renderer over the view itself.
    static void paint_annotation(Session& s, ui::DrawList& out, const ui::Rect& r) {
        const player::annotate::Draft& d = viewport_annotate_state(s).desk.draft;
        const player::annotate::ImageInfo& image = d.info.image;
        const ui::Rect shown = player::annotate::fit_picture(r, image.width, image.height);
        if (scene_view(s).available() && viewport_annotate_shows_picture(s)) out.image(shown, ui::TextureRef{kAnnotateImageKey, image.width, image.height}, ui::Color::rgba(1, 1, 1, 1));
        player::annotate::paint_marks(out, shown, d.marks);
    }
    // Hidden while editing: its wires and its marker go with it.
    static bool concealed(const Session& s, const scene::Document& doc, scene::LocalId id) { return !s.playing() && mark_of(s.edit_marks.hidden, doc, id) != Mark::None; }
    // The terrain's height at a point, `missing` where none is loaded.
    static float ground_under(Session& s, float x, float z, float missing, float ref_y = 0.0f) {
        ecs::World* world = scene_view(s).shown_world();
        if (world == nullptr) return missing;
        physics::QueryFilter statics;
        statics.kinematics = statics.dynamics = statics.triggers = false;
        for (const physics::Hit& h : physics::raycast_all(*world, {x, ref_y + 10000.0f, z}, {0, -1, 0}, 20000.0f, statics)) if (physics::is_terrain_hit(*world, h)) return h.point.y;
        return missing;
    }
    // A streamed world's resident chunks outlined on the ground: activated green, loaded amber, loading grey, failed red.
    void paint_chunks(Session& s, Aids& aids) {
        SceneView& v = scene_view(s);
        const StreamedWorld* w = v.streamed();
        if (w == nullptr || !helper_kind_on(s, HelperKind::Chunks)) { chunk_ground_.clear(); chunk_origin_ = {}; return; }
        ecs::World* world = v.shown_world();
        const scene::SceneOrigin* origin = world != nullptr ? scene::find_scene_origin(*world) : nullptr;
        const ChunkOrigin cur{origin != nullptr, origin != nullptr ? origin->space : scene::WorldSpace::Geodetic,
                              origin != nullptr ? origin->ecef : core::Vec3d{}, origin != nullptr ? origin->frame_ecef : core::Vec3d{}};
        if (cur != chunk_origin_) { chunk_ground_.clear(); chunk_origin_ = cur; }
        const scene::GridFrame grid = world != nullptr ? scene::GridFrame(*world) : scene::GridFrame{};
        const streaming::GridLookup& g = w->index.grid();
        const std::uint32_t chunks = w->index.grid_chunk_count();
        // the ground under the borders, a side in kBorder parts: read when a chunk's ground comes or goes, and again one chunk a paint
        constexpr int kBorder = 32;
        const float base_y = origin != nullptr ? scene::to_local(*world, grid.to_world({0.0, 0.0, 0.0})).y : 0.0f;
        const float under = ground_under(s, s.camera.x, s.camera.z, base_y, s.camera.y);
        chunk_turn_ = chunks != 0 ? (chunk_turn_ + 1) % chunks : 0;
        for (std::uint32_t c = 0; c < chunks; ++c) {
            int rank = 0;
            for (std::uint32_t u = c; u < w->index.unit_count(); u += w->index.chunk_count()) {
                const streaming::ChunkState st = w->residency.state(u);
                rank = std::max(rank, st == streaming::ChunkState::Activated ? 4 : st == streaming::ChunkState::Failed ? 3 : st == streaming::ChunkState::Loaded ? 2 : st == streaming::ChunkState::Unloaded ? 0 : 1);
            }
            if (rank == 0) { chunk_ground_.erase(c); continue; }
            const ui::Color color = rank == 4 ? ui::Color::rgba(0.35f, 0.9f, 0.45f, 0.9f) : rank == 3 ? ui::Color::rgba(0.95f, 0.3f, 0.25f, 0.9f) : rank == 2 ? ui::Color::rgba(0.95f, 0.7f, 0.25f, 0.8f) : ui::Color::rgba(0.6f, 0.62f, 0.66f, 0.7f);
            const streaming::ChunkRecord& r = w->index.record(c);
            const double inset = g.cell * 0.01;
            const double x0 = g.origin_x + static_cast<double>(r.x) * g.cell + inset, z0 = g.origin_z + static_cast<double>(r.z) * g.cell + inset;
            const double x1 = x0 + g.cell - 2.0 * inset, z1 = z0 + g.cell - 2.0 * inset;
            const double corners[5][2] = {{x0, z0}, {x1, z0}, {x1, z1}, {x0, z1}, {x0, z0}};
            const auto place = [&](int i, float* at) {
                const int side = std::min(i / kBorder, 3);
                const double t = static_cast<double>(i - side * kBorder) / static_cast<double>(kBorder);
                const double ax = corners[side][0] + (corners[side + 1][0] - corners[side][0]) * t;
                const double az = corners[side][1] + (corners[side + 1][1] - corners[side][1]) * t;
                if (origin != nullptr) {
                    const schema::Vec3 l = scene::to_local(*world, grid.to_world({ax, 0.0, az}));
                    at[0] = l.x; at[1] = l.y; at[2] = l.z;
                } else {
                    at[0] = static_cast<float>(ax); at[1] = 0.0f; at[2] = static_cast<float>(az);
                }
            };
            ChunkGround& ground = chunk_ground_[c];
            if (ground.rank != rank || ground.y.empty() || chunk_turn_ == c) {
                ground.rank = rank;
                ground.y.assign(4 * kBorder + 1, under);
                for (int i = 0; i <= 4 * kBorder; ++i) {
                    float at[3];
                    place(i, at);
                    const float fallback = i > 0 ? ground.y[static_cast<std::size_t>(i) - 1] : (under != base_y ? under : at[1]);
                    ground.y[static_cast<std::size_t>(i)] = ground_under(s, at[0], at[2], fallback, at[1]);
                }
            }
            for (int i = 0; i < 4 * kBorder; ++i) {
                float a[3], b[3];
                place(i, a); place(i + 1, b);
                a[1] = ground.y[static_cast<std::size_t>(i)] + 0.3f; b[1] = ground.y[static_cast<std::size_t>(i) + 1] + 0.3f;
                aids.line(a, b, 1.5f, color, false);
            }
        }
    }
    static void paint_camera_rigs(Session& session, GizmoRecorder& aids, const scene::Document& doc) {
        const auto color = ui::Color::rgba(0.35f, 0.9f, 0.95f, 1);
        const auto line_to = [&](const float origin[3], const Value* reference) {
            if (!reference || reference->type() != core::json::Type::String) return;
            const auto target = scene::LocalId::parse(reference->as_string());
            if (!doc.find(target)) return;
            float end[3];
            entity_position(session, doc, target, end);
            aids.line(origin, end, 2, color, true);
            aids.point(end, GizmoKind::Diamond, 28, 4, 8, color, true);
        };
        for (const scene::LocalId id : session.selection()) {
            const scene::Entity* entity = doc.find(id);
            if (!entity) continue;
            aids.begin(id, "CameraRig");
            float origin[3];
            entity_position(session, doc, id, origin);
            if (const auto rig = entity->components.find("CameraRig"); rig != entity->components.end()) {
                line_to(origin, rig->second.find("target"));
                if (const auto group = entity->components.find("CameraGroup"); group != entity->components.end()) {
                    const Value* members = group->second.find("members");
                    if (members && members->type() == core::json::Type::Array)
                        for (const Value& member : members->as_array()) line_to(origin, member.find("entity"));
                }
            }
            const Value* bounds = nullptr;
            scene::LocalId volume = id;
            if (const auto confiner = entity->components.find("CameraConfiner"); confiner != entity->components.end()) {
                const Value* reference = confiner->second.find("volume");
                if (reference && reference->type() == core::json::Type::String)
                    volume = scene::LocalId::parse(reference->as_string());
            }
            const scene::Entity* volume_entity = doc.find(volume);
            if (volume_entity) {
                const auto found = volume_entity->components.find("CameraBounds");
                if (found != volume_entity->components.end()) bounds = &found->second;
            }
            if (!bounds) continue;
            float minimum[3] = {-10, -10, -10}, maximum[3] = {10, 10, 10};
            const auto read = [](const Value* field, float out[3]) {
                if (!field || field->type() != core::json::Type::Array || field->as_array().size() != 3) return;
                for (std::size_t axis = 0; axis < 3; ++axis)
                    if (field->as_array()[axis].is_number()) out[axis] = static_cast<float>(field->as_array()[axis].as_double());
            };
            read(bounds->find("min"), minimum);
            read(bounds->find("max"), maximum);
            const auto transform = document_matrix(session, doc, volume);
            float corners[8][3];
            for (int corner = 0; corner < 8; ++corner) {
                const float point[3] = {corner & 1 ? maximum[0] : minimum[0],
                                        corner & 2 ? maximum[1] : minimum[1],
                                        corner & 4 ? maximum[2] : minimum[2]};
                for (int row = 0; row < 3; ++row)
                    corners[corner][row] = transform.at(row, 0) * point[0] + transform.at(row, 1) * point[1] +
                                           transform.at(row, 2) * point[2] + transform.at(row, 3);
            }
            for (int corner = 0; corner < 8; ++corner)
                for (const int axis : {1, 2, 4})
                    if ((corner & axis) == 0) aids.line(corners[corner], corners[corner | axis], 1.5f, color, true);
        }
    }
    // The selected crouch and climb volumes (manual 35): the box, and for a climb the way up its face with an arrow into the wall.
    static void paint_character_volumes(Session& session, GizmoRecorder& aids, const scene::Document& doc) {
        for (const scene::LocalId id : session.selection()) {
            const scene::Entity* entity = doc.find(id);
            if (!entity) continue;
            const auto found = entity->components.find("CharacterVolume");
            if (found == entity->components.end()) continue;
            aids.begin(id, "CharacterVolume");
            float size[3] = {2, 2, 2}, center[3] = {0, 0, 0};
            const auto read = [&](const char* name, float out[3]) {
                const Value* field = found->second.find(name);
                if (!field || field->type() != core::json::Type::Array || field->as_array().size() != 3) return;
                for (std::size_t axis = 0; axis < 3; ++axis)
                    if (field->as_array()[axis].is_number()) out[axis] = static_cast<float>(field->as_array()[axis].as_double());
            };
            read("size", size);
            read("center", center);
            const Value* mode = found->second.find("mode");
            const bool climb = mode && mode->type() == core::json::Type::String && mode->as_string() == "Climb";
            const auto color = climb ? ui::Color::rgba(0.55f, 0.95f, 0.45f, 1) : ui::Color::rgba(0.95f, 0.75f, 0.35f, 1);
            const auto transform = document_matrix(session, doc, id);
            // a place in the box, each axis -1 to 1
            const auto line = [&](std::array<float, 3> from, std::array<float, 3> to) {
                float ends[2][3];
                for (int end = 0; end < 2; ++end) {
                    const auto& u = end == 0 ? from : to;
                    const float p[3] = {center[0] + u[0] * size[0] * 0.5f, center[1] + u[1] * size[1] * 0.5f, center[2] + u[2] * size[2] * 0.5f};
                    for (int row = 0; row < 3; ++row)
                        ends[end][row] = transform.at(row, 0) * p[0] + transform.at(row, 1) * p[1] + transform.at(row, 2) * p[2] + transform.at(row, 3);
                }
                aids.line(ends[0], ends[1], 1.5f, color, true);
            };
            for (const float a : {-1.0f, 1.0f})
                for (const float b : {-1.0f, 1.0f}) {
                    line({-1, a, b}, {1, a, b});
                    line({a, -1, b}, {a, 1, b});
                    line({a, b, -1}, {a, b, 1});
                }
            if (!climb) continue;
            line({0, -1, 1}, {0, 1, 1});
            line({0, 0, -1}, {0, 0, 1});
            line({-0.2f, 0, 0.6f}, {0, 0, 1});
            line({0.2f, 0, 0.6f}, {0, 0, 1});
        }
    }
    // The selected joints (manual 35): the line between the two points, the axis of body B's frame with a slider's way, a hinge's range as a fan.
    static void paint_joints(Session& session, GizmoRecorder& aids, const scene::Document& doc) {
        using Point = std::array<float, 3>;
        const auto color = ui::Color::rgba(1.0f, 0.55f, 0.85f, 1);
        for (const scene::LocalId id : session.selection()) {
            const scene::Entity* entity = doc.find(id);
            if (!entity) continue;
            const auto found = entity->components.find("Joint");
            if (found == entity->components.end()) continue;
            aids.begin(id, "Joint");
            const Value& joint = found->second;
            const auto text = [&](const char* name) { const Value* v = joint.find(name); return v && v->type() == core::json::Type::String ? v->as_string() : std::string(); };
            const auto number = [&](const char* name, float otherwise) { const Value* v = joint.find(name); return v && v->is_number() ? static_cast<float>(v->as_double()) : otherwise; };
            const auto read = [&](const char* name, float* out, std::size_t n) {
                const Value* v = joint.find(name);
                if (!v || v->type() != core::json::Type::Array || v->as_array().size() != n) return;
                for (std::size_t i = 0; i < n; ++i)
                    if (v->as_array()[i].is_number()) out[i] = static_cast<float>(v->as_array()[i].as_double());
            };
            const std::string body_a = text("body_a"), body_b = text("body_b"), kind = text("kind");
            const scene::LocalId a = body_a.empty() ? id : scene::LocalId::parse(body_a), b = scene::LocalId::parse(body_b);
            if (!doc.find(a) || (!body_b.empty() && !doc.find(b))) continue;
            float anchor_a[3] = {}, anchor_b[3] = {}, q[4] = {0, 0, 0, 1};
            read("anchor_a", anchor_a, 3);
            read("anchor_b", anchor_b, 3);
            read("rotation_b", q, 4);
            const scene::Mat4 on_a = document_matrix(session, doc, a), on_b = body_b.empty() ? scene::Mat4{} : document_matrix(session, doc, b);
            const auto place = [](const scene::Mat4& m, const float* p) {
                Point out{};
                for (int row = 0; row < 3; ++row) out[static_cast<std::size_t>(row)] = m.at(row, 0) * p[0] + m.at(row, 1) * p[1] + m.at(row, 2) * p[2] + m.at(row, 3);
                return out;
            };
            const Point from = place(on_a, anchor_a), at = place(on_b, anchor_b);
            // an axis of the frame on B in the world, one metre long: B's scale moves the anchor, never the way
            const auto axis = [&](float x, float y, float z) {
                const float t[3] = {2 * (q[1] * z - q[2] * y), 2 * (q[2] * x - q[0] * z), 2 * (q[0] * y - q[1] * x)};
                const float v[3] = {x + q[3] * t[0] + q[1] * t[2] - q[2] * t[1], y + q[3] * t[1] + q[2] * t[0] - q[0] * t[2], z + q[3] * t[2] + q[0] * t[1] - q[1] * t[0]};
                Point out{};
                for (int row = 0; row < 3; ++row) out[static_cast<std::size_t>(row)] = on_b.at(row, 0) * v[0] + on_b.at(row, 1) * v[1] + on_b.at(row, 2) * v[2];
                const float length = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
                for (float& c : out) c = length > 0 ? c / length : 0;
                return out;
            };
            const auto along = [&](const Point& u, float metres) { return Point{at[0] + u[0] * metres, at[1] + u[1] * metres, at[2] + u[2] * metres}; };
            const auto line = [&](const Point& p, const Point& r) { aids.line(p.data(), r.data(), 1.5f, color, true); };
            line(from, at);
            for (const Point& u : {Point{1, 0, 0}, Point{0, 1, 0}, Point{0, 0, 1}}) line(along(u, -0.06f), along(u, 0.06f));
            const Point x = axis(1, 0, 0), y = axis(0, 1, 0), z = axis(0, 0, 1);
            if (kind == "Slider") {
                const float low = std::min(number("travel_min", -1), 0.0f), high = std::max(number("travel_max", 1), 0.0f);
                line(along(x, low), along(x, high));
                for (const float end : {low, high}) {
                    const Point c = along(x, end);
                    line({c[0] - y[0] * 0.1f, c[1] - y[1] * 0.1f, c[2] - y[2] * 0.1f}, {c[0] + y[0] * 0.1f, c[1] + y[1] * 0.1f, c[2] + y[2] * 0.1f});
                }
            } else if (kind == "Hinge" || kind == "SwingTwist") {
                line(along(x, -0.5f), along(x, 0.5f));
                const float low = std::clamp(number("limit_min", -180), -180.0f, 0.0f), high = std::clamp(number("limit_max", 180), 0.0f, 180.0f);
                constexpr int kSegments = 24;
                constexpr float kRadius = 0.4f, kRadians = 0.017453292519943295f;
                Point before = at;
                for (int i = 0; i <= kSegments; ++i) {
                    const float angle = (low + (high - low) * static_cast<float>(i) / static_cast<float>(kSegments)) * kRadians;
                    const float c = std::cos(angle) * kRadius, s = std::sin(angle) * kRadius;
                    const Point rim{at[0] + y[0] * c + z[0] * s, at[1] + y[1] * c + z[1] * s, at[2] + y[2] * c + z[2] * s};
                    line(before, rim);
                    before = rim;
                }
                line(before, at);
            }
        }
    }
    // Splines (manual 36, "Editor"): each curve as a polyline in the world, its rotation-minimising frames as short axes (right red, up green, tangent blue)
    // and its control points as squares; the selected spline is drawn opaque.
    static void paint_splines(Session& s, GizmoRecorder& aids, const scene::Document& doc) {
        constexpr std::size_t kMaxSplines = 64, kMaxPoints = 1024;
        constexpr int kMaxSegments = 512;
        std::size_t drawn = 0;
        auto number = [](const Value& v) { return v.is_number() ? v.as_double() : 0.0; };
        for (const scene::LocalId id : doc.all()) {
            if (concealed(s, doc, id)) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const auto ci = e->components.find("Spline");
            if (ci == e->components.end() || !helper_shown(s, HelperKind::Splines, doc, id, &aids.selection)) continue;
            const Value* pts = ci->second.find("points");
            if (pts == nullptr || pts->type() != core::json::Type::Array || pts->as_array().size() < 2 || pts->as_array().size() > kMaxPoints) continue;
            if (drawn++ >= kMaxSplines) break;
            aids.begin(id, "Spline");
            const bool selected = aids.selection.contains(id.value);
            const float alpha = selected ? 1.0f : 0.6f;
            const scene::Mat4 m = document_matrix(s, doc, id);
            std::vector<spline::Vec3d> world;
            for (const Value& p : pts->as_array()) {
                if (p.type() != core::json::Type::Array || p.as_array().size() < 3) continue;
                const double x = number(p.as_array()[0]), y = number(p.as_array()[1]), z = number(p.as_array()[2]);
                auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * x + static_cast<double>(m.at(r, 1)) * y + static_cast<double>(m.at(r, 2)) * z + static_cast<double>(m.at(r, 3)); };
                world.push_back(spline::Vec3d{row(0), row(1), row(2)});
            }
            const Value* closed = ci->second.find("closed");
            const Value* tension = ci->second.find("tension");
            const Value* samples = ci->second.find("samples_per_segment");
            const spline::Curve curve = spline::Curve::build(world, closed != nullptr && closed->type() == core::json::Type::Bool && closed->as_bool(), tension != nullptr && tension->is_number() ? tension->as_double() : 0.5,
                                                              samples != nullptr && samples->is_number() ? std::max<std::uint32_t>(4, core::saturate_cast<std::uint32_t>(samples->as_double())) : 32u);
            const ui::Color curve_color = ui::Color::rgba(0.8f, 0.5f, 0.95f, alpha);
            auto line3 = [&](spline::Vec3d a, spline::Vec3d b, float width, ui::Color c) {
                const float p[3] = {static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)}, q[3] = {static_cast<float>(b.x), static_cast<float>(b.y), static_cast<float>(b.z)};
                aids.line(p, q, width, c, selected);
            };
            const auto region = e->components.find("EnvironmentRegion");
            if (region != e->components.end() && world.size() >= 3) {
                const auto* low = region->second.find("min_y");
                const auto* high = region->second.find("max_y");
                const double bottom = static_cast<double>(m.m[13]) + (low ? number(*low) : 0);
                const double top = static_cast<double>(m.m[13]) + (high ? number(*high) : 0);
                const auto edge = ui::Color::rgba(0.20f, 0.90f, 0.82f, alpha);
                const auto wall = ui::Color::rgba(0.20f, 0.90f, 0.82f, alpha * 0.55f);
                auto a = world.back();
                for (const auto& b : world) {
                    line3(a, b, selected ? 2.0f : 1.0f, edge);
                    if (top > bottom) {
                        line3({a.x, bottom, a.z}, {b.x, bottom, b.z}, 1, wall);
                        line3({a.x, top, a.z}, {b.x, top, b.z}, 1, wall);
                        line3({a.x, bottom, a.z}, {a.x, top, a.z}, 1, wall);
                    }
                    a = b;
                }
            } else if (!curve.empty()) {
                const int segments = std::clamp(static_cast<int>(curve.length()), 16, kMaxSegments);
                spline::Vec3d prev = curve.evaluate(0).position;
                for (int i = 1; i <= segments; ++i) {
                    const spline::Vec3d p = curve.evaluate(curve.length() * static_cast<double>(i) / static_cast<double>(segments)).position;
                    line3(prev, p, selected ? 2.0f : 1.0f, curve_color);
                    prev = p;
                }
                if (selected) {
                    const double step = std::max(1.0, curve.length() / 24.0);
                    for (const spline::Frame& f : spline::build_frames(curve, step)) {
                        line3(f.position, spline::Vec3d{f.position.x + f.binormal.x, f.position.y + f.binormal.y, f.position.z + f.binormal.z}, 1.0f, ui::Color::rgba(0.95f, 0.3f, 0.3f, 0.9f));
                        line3(f.position, spline::Vec3d{f.position.x + f.normal.x, f.position.y + f.normal.y, f.position.z + f.normal.z}, 1.0f, ui::Color::rgba(0.3f, 0.9f, 0.3f, 0.9f));
                        line3(f.position, spline::Vec3d{f.position.x + f.tangent.x, f.position.y + f.tangent.y, f.position.z + f.tangent.z}, 1.0f, ui::Color::rgba(0.35f, 0.55f, 0.95f, 0.9f));
                    }
                }
            }
            // the sweep's width at each control point, a bar across the rolled section in the entity's own metres
            const auto si = e->components.find("SplineSweep");
            const Value* widths = si != e->components.end() ? si->second.find("widths") : nullptr;
            if (selected && widths != nullptr && widths->type() == core::json::Type::Array && !widths->as_array().empty()) {
                std::vector<spline::Vec3d> local;
                for (const Value& p : pts->as_array())
                    if (p.type() == core::json::Type::Array && p.as_array().size() >= 3) local.push_back(spline::Vec3d{number(p.as_array()[0]), number(p.as_array()[1]), number(p.as_array()[2])});
                const spline::Curve own = spline::Curve::build(local, closed != nullptr && closed->type() == core::json::Type::Bool && closed->as_bool(), tension != nullptr && tension->is_number() ? tension->as_double() : 0.5, 32);
                std::vector<double> at;
                for (std::size_t i = 0; i < local.size() && i < widths->as_array().size(); ++i) at.push_back(own.distance_at_segment(i));
                const std::vector<spline::Frame> frames = own.empty() ? std::vector<spline::Frame>{} : spline::build_frames(own, at);
                auto to_world = [&](spline::Vec3d v) {
                    auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * v.x + static_cast<double>(m.at(r, 1)) * v.y + static_cast<double>(m.at(r, 2)) * v.z + static_cast<double>(m.at(r, 3)); };
                    return spline::Vec3d{row(0), row(1), row(2)};
                };
                const Value* rolls = si->second.find("rolls");
                for (std::size_t i = 0; i < frames.size(); ++i) {
                    const double half = number(widths->as_array()[i]) / 2;
                    const bool rolled = rolls != nullptr && rolls->type() == core::json::Type::Array && i < rolls->as_array().size();
                    const spline::Frame f = rolled ? spline::rolled(frames[i], number(rolls->as_array()[i])) : frames[i];
                    const spline::Vec3d left{f.position.x - f.binormal.x * half, f.position.y - f.binormal.y * half, f.position.z - f.binormal.z * half};
                    const spline::Vec3d right{f.position.x + f.binormal.x * half, f.position.y + f.binormal.y * half, f.position.z + f.binormal.z * half};
                    line3(to_world(left), to_world(right), 2.0f, ui::Color::rgba(0.3f, 0.85f, 0.95f, 1.0f));
                }
            }
            for (std::size_t i = 0; i < world.size(); ++i) {
                const float at[3] = {static_cast<float>(world[i].x), static_cast<float>(world[i].y), static_cast<float>(world[i].z)};
                aids.point(at, GizmoKind::Marker, 70.0f, 4.0f, 12.0f, selected ? ui::Color::rgba(1, 0.75f, 0.2f, 1) : ui::Color::rgba(0.8f, 0.5f, 0.95f, 0.8f), selected);
            }
        }
    }
    // AR routes (manual 40, "Track and stations"): map markers, station rings, windows and target lines.
    static void paint_ar(Session& s, GizmoRecorder& aids, const scene::Document& doc) {
        constexpr std::size_t kMaxStations = 512;
        auto line3 = [&](spline::Vec3d a, spline::Vec3d b, float width, ui::Color c) {
            const float p[3] = {static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)}, q[3] = {static_cast<float>(b.x), static_cast<float>(b.y), static_cast<float>(b.z)};
            aids.line(p, q, width, c, false);
        };
        auto picked = [&](scene::LocalId id) { return aids.selection.contains(id.value); };
        for (const scene::LocalId route : doc.all()) {
            if (concealed(s, doc, route)) continue;
            const scene::Entity* e = doc.find(route);
            if (e == nullptr) continue;
            const auto rc = e->components.find("ArRoute");
            if (rc == e->components.end()) continue;
            // a route's stations and its track show the whole route
            const Value* on_track = rc->second.find("track");
            bool shown = helper_shown(s, HelperKind::Ar, doc, route, &aids.selection) || (on_track != nullptr && on_track->type() == core::json::Type::String && helper_shown(s, HelperKind::Ar, doc, scene::LocalId::parse(on_track->as_string()), &aids.selection));
            for (const scene::LocalId id : s.selection()) if (const scene::Entity* st = doc.find(id); st != nullptr && st->components.contains("RouteStation")) shown = shown || helper_kind_on(s, HelperKind::Ar);
            if (!shown) continue;
            aids.begin(route, "ArRoute");
            const float alpha = picked(route) ? 1.0f : 0.6f;
            ArMarkerView markers;
            (void)ar_markers_view(s, doc, route, markers);
            const ui::Color marker_color = ui::Color::rgba(0.2f, 0.85f, 0.8f, alpha);
            for (const ArMarkerView::Marker& m : markers.markers) {
                for (int i = 0; i < 4; ++i) line3(m.corners[i], m.corners[(i + 1) % 4], 1.5f, marker_color);
                const spline::Vec3d a = m.corners[0], b = m.corners[1], d = m.corners[3], c = m.corners[4];
                const double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, vx = d.x - a.x, vy = d.y - a.y, vz = d.z - a.z;
                const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx, len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 0) line3(c, spline::Vec3d{c.x + 0.5 * nx / len, c.y + 0.5 * ny / len, c.z + 0.5 * nz / len}, 1.0f, marker_color);
            }
            const Value* track = rc->second.find("track");
            ArTrackView view;
            if (track == nullptr || track->type() != core::json::Type::String || !ar_track_view(s, doc, route, scene::LocalId::parse(track->as_string()), view)) continue;
            std::size_t drawn = 0;
            for (const scene::LocalId id : doc.all()) {
                const scene::Entity* st = doc.find(id);
                if (st == nullptr) continue;
                const auto sc = st->components.find("RouteStation");
                if (sc == st->components.end() || drawn++ >= kMaxStations) continue;
                const Value* sv = sc->second.find("start");
                const Value* lv = sc->second.find("length");
                const double start = sv != nullptr && sv->is_number() && std::isfinite(sv->as_double()) ? sv->as_double() : 0,
                             length = lv != nullptr && lv->is_number() && std::isfinite(lv->as_double()) ? std::max(0.0, lv->as_double()) : 0;
                aids.begin(id, "RouteStation");
                const bool on = picked(id);
                const ui::Color c = on ? ui::Color::rgba(1, 0.75f, 0.2f, 1) : ui::Color::rgba(0.95f, 0.55f, 0.2f, alpha);
                const spline::Vec3d p = view.point(start);
                spline::Vec3d prev{p.x + 0.6, p.y, p.z};
                for (int k = 1; k <= 24; ++k) {
                    double sn = 0, cs = 0;
                    core::detmath::sincos(6.283185307179586 * k / 24, sn, cs);
                    const spline::Vec3d q{p.x + 0.6 * cs, p.y, p.z + 0.6 * sn};
                    line3(prev, q, on ? 2.5f : 1.5f, c);
                    prev = q;
                }
                if (length > 0) {
                    const int steps = static_cast<int>(std::clamp(length * 2, 1.0, 128.0));
                    spline::Vec3d a = p;
                    for (int k = 1; k <= steps; ++k) {
                        const spline::Vec3d b = view.point(start + length * k / steps);
                        line3(a, b, on ? 4.0f : 3.0f, c);
                        a = b;
                    }
                }
                if (const Value* t = sc->second.find("target"); t != nullptr && t->type() == core::json::Type::String && !t->as_string().empty()) {
                    const scene::LocalId target = scene::LocalId::parse(t->as_string());
                    if (doc.find(target) != nullptr) {
                        float wx, wy, wz;
                        position_of(s, doc, target, wx, wy, wz);
                        line3(p, spline::Vec3d{static_cast<double>(wx), static_cast<double>(wy), static_cast<double>(wz)}, 1.0f, ui::Color::rgba(0.95f, 0.55f, 0.2f, 0.5f * alpha));
                    }
                }
            }
        }
    }
    // a weather zone's box (twelve edges) or sphere (three great circles) placed as the engine places it, and its blend's inner surface
    template <class Line> static void paint_zone(const Value& zone, const scene::Mat4& m, float alpha, bool selected, Line& line) {
        auto number = [&](const char* key, float fallback) { const Value* v = zone.find(key); return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback; };
        float axis[3][3], scale[3];
        for (int c = 0; c < 3; ++c) {
            scale[c] = std::sqrt(m.at(0, c) * m.at(0, c) + m.at(1, c) * m.at(1, c) + m.at(2, c) * m.at(2, c));
            for (int r = 0; r < 3; ++r) axis[c][r] = scale[c] > 0 ? m.at(r, c) / scale[c] : (r == c ? 1.0f : 0.0f);
        }
        const float centre[3] = {m.at(0, 3), m.at(1, 3), m.at(2, 3)};
        auto point = [&](float x, float y, float z, float* o) { for (int r = 0; r < 3; ++r) o[r] = centre[r] + axis[0][r] * x + axis[1][r] * y + axis[2][r] * z; };
        const float blend = std::max(0.0f, number("blend", 50));
        const Value* shape = zone.find("shape");
        const bool sphere = shape != nullptr && shape->type() == core::json::Type::String && shape->as_string() == "Sphere";
        for (int ring = 0; ring < 2; ++ring) {
            const ui::Color c = ui::Color::rgba(0.78f, 0.74f, 0.95f, alpha * (ring == 0 ? 0.9f : 0.4f));
            const float width = selected && ring == 0 ? 2.0f : 1.0f;
            const float inset = ring == 0 ? 0.0f : blend;
            if (ring == 1 && inset <= 0) break;
            if (sphere) {
                const float radius = number("radius", 200) * std::max(scale[0], std::max(scale[1], scale[2])) - inset;
                if (radius <= 0) break;
                constexpr int kSegments = 48;
                for (int plane = 0; plane < 3; ++plane) {
                    float prev[3], cur[3];
                    for (int i = 0; i <= kSegments; ++i) {
                        const float a = 6.2831853f * static_cast<float>(i) / static_cast<float>(kSegments), u = radius * std::cos(a), v = radius * std::sin(a);
                        float l[3] = {0, 0, 0};
                        l[plane] = u;
                        l[(plane + 1) % 3] = v;
                        point(l[0], l[1], l[2], cur);
                        if (i > 0) line(prev, cur, width, c);
                        std::copy(cur, cur + 3, prev);
                    }
                }
            } else {
                float size[3] = {400, 200, 400};
                if (const Value* v = zone.find("size"); v != nullptr && v->type() == core::json::Type::Array && v->as_array().size() >= 3)
                    for (int i = 0; i < 3; ++i) if (v->as_array()[static_cast<std::size_t>(i)].is_number()) size[i] = static_cast<float>(v->as_array()[static_cast<std::size_t>(i)].as_double());
                const float h[3] = {size[0] * scale[0] / 2 - inset, size[1] * scale[1] / 2 - inset, size[2] * scale[2] / 2 - inset};
                if (h[0] <= 0 || h[1] <= 0 || h[2] <= 0) break;
                float corner[8][3];
                for (int k = 0; k < 8; ++k) point((k & 1) != 0 ? h[0] : -h[0], (k & 2) != 0 ? h[1] : -h[1], (k & 4) != 0 ? h[2] : -h[2], corner[k]);
                for (int k = 0; k < 8; ++k)
                    for (const int bit : {1, 2, 4}) if ((k & bit) == 0) line(corner[k], corner[k | bit], width, c);
            }
        }
    }
    // a mist source's mouth, its plume's end without wind and the four lines between them (manual 38)
    template <class Line> static void paint_mist(const Value& source, const scene::Mat4& m, float alpha, bool selected, Line& line) {
        weather::MistSource s;
        auto number = [&](const char* key, float& v) { if (const Value* o = source.find(key); o != nullptr && o->is_number()) v = static_cast<float>(o->as_double()); };
        number("radius", s.radius); number("life", s.life);
        float own[3] = {s.velocity.x, s.velocity.y, s.velocity.z};
        if (const Value* v = source.find("velocity"); v != nullptr && v->type() == core::json::Type::Array && v->as_array().size() >= 3)
            for (std::size_t i = 0; i < 3; ++i) if (v->as_array()[i].is_number()) own[i] = static_cast<float>(v->as_array()[i].as_double());
        float way[3] = {0, 0, 0};
        for (int c = 0; c < 3; ++c) {
            const float l = std::sqrt(m.at(0, c) * m.at(0, c) + m.at(1, c) * m.at(1, c) + m.at(2, c) * m.at(2, c));
            for (int r = 0; r < 3 && l > 0; ++r) way[r] += m.at(r, c) / l * own[c];
        }
        const float speed = std::sqrt(way[0] * way[0] + way[1] * way[1] + way[2] * way[2]);
        float side[2][3] = {{1, 0, 0}, {0, 0, 1}};
        if (speed > 1e-4f) {
            const float d[3] = {way[0] / speed, way[1] / speed, way[2] / speed}, up[3] = {std::fabs(d[1]) < 0.9f ? 0.0f : 1.0f, std::fabs(d[1]) < 0.9f ? 1.0f : 0.0f, 0.0f};
            float a[3] = {up[1] * d[2] - up[2] * d[1], up[2] * d[0] - up[0] * d[2], up[0] * d[1] - up[1] * d[0]};
            const float l = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
            for (float& v : a) v /= l;
            for (int r = 0; r < 3; ++r) { side[0][r] = a[r]; side[1][r] = d[(r + 1) % 3] * a[(r + 2) % 3] - d[(r + 2) % 3] * a[(r + 1) % 3]; }
        }
        const ui::Color c = ui::Color::rgba(0.78f, 0.88f, 0.95f, alpha);
        constexpr int kSegments = 24;
        const float length = speed * s.life;
        auto point = [&](int i, float along, float* o) {
            const float a = 6.2831853f * static_cast<float>(i) / static_cast<float>(kSegments), wide = s.radius + weather::kMistSpread * length * along;
            for (int r = 0; r < 3; ++r) o[r] = m.at(r, 3) + way[r] * s.life * along + wide * (side[0][r] * std::cos(a) + side[1][r] * std::sin(a));
        };
        for (int end = 0; end < 2; ++end)
            for (int i = 0; i < kSegments; ++i) {
                float a[3], b[3];
                point(i, static_cast<float>(end), a);
                point(i + 1, static_cast<float>(end), b);
                line(a, b, selected ? 2.0f : 1.0f, c);
            }
        for (int i = 0; i < kSegments; i += kSegments / 4) {
            float a[3], b[3];
            point(i, 0, a);
            point(i, 1, b);
            line(a, b, 1.0f, c);
        }
    }
    // A dry volume (manual 37, "Dry volumes"): its box, a mesh's by its bounds, and on a selected mask the border on the box's top
    struct MaskBorder { std::shared_ptr<const water::DryField> field; std::vector<std::array<float, 4>> lines; };
    static const std::vector<std::array<float, 4>>& mask_border(std::uint64_t asset, const std::shared_ptr<const water::DryField>& field) {
        static std::unordered_map<std::uint64_t, MaskBorder> kept;
        if (kept.size() > 64 && !kept.contains(asset)) kept.clear();
        MaskBorder& b = kept[asset];
        if (b.field == field) return b.lines;
        b.field = field;
        b.lines.clear();
        const std::uint32_t step = std::max(1u, std::max(field->nx, field->nz) / 512u);
        const auto dry = [&](std::uint32_t x, std::uint32_t z) { return static_cast<float>(field->cells[std::size_t{z} * field->nx + x]) - 127.5f; };
        for (std::uint32_t z = 0; z + step < field->nz; z += step)
            for (std::uint32_t x = 0; x + step < field->nx; x += step) {
                const float corner[4][3] = {{static_cast<float>(x), static_cast<float>(z), dry(x, z)}, {static_cast<float>(x + step), static_cast<float>(z), dry(x + step, z)},
                                            {static_cast<float>(x + step), static_cast<float>(z + step), dry(x + step, z + step)}, {static_cast<float>(x), static_cast<float>(z + step), dry(x, z + step)}};
                float cut[4][2];
                int n = 0;
                for (int e = 0; e < 4; ++e) {
                    const float *p = corner[e], *q = corner[(e + 1) % 4];
                    if ((p[2] >= 0) == (q[2] >= 0)) continue;
                    const float t = p[2] / (p[2] - q[2]);
                    for (int k = 0; k < 2; ++k) cut[n][k] = (p[k] + (q[k] - p[k]) * t + 0.5f) / static_cast<float>(k == 0 ? field->nx : field->nz) - 0.5f;
                    ++n;
                }
                for (int k = 0; k + 1 < n; k += 2) b.lines.push_back({cut[k][0], cut[k][1], cut[k + 1][0], cut[k + 1][1]});
            }
        return b.lines;
    }
    template <class Line> static void paint_dry(const Value& value, const scene::Mat4& m, float alpha, bool selected, Line& line) {
        water::WaterExcluder x;
        std::vector<schema::Issue> issues;
        if (const schema::Type* type = schema::find_type("WaterExcluder"); type == nullptr || !schema::from_json(*type, value, &x, issues, scene::scene_ref_codec())) return;
        const ui::Color c = ui::Color::rgba(1.0f, 0.68f, 0.32f, alpha);
        const std::uint64_t asset = x.shape == water::ExcluderShape::Mesh ? x.mesh.id : x.shape == water::ExcluderShape::Mask ? x.mask.id : 0;
        const auto field = asset != 0 && (selected || x.shape == water::ExcluderShape::Mesh) ? water::dry_field({asset, x.shape, x.outline}) : nullptr;
        float lo[3] = {x.center.x - x.size.x / 2, x.center.y - x.size.y / 2, x.center.z - x.size.z / 2}, hi[3] = {x.center.x + x.size.x / 2, x.center.y + x.size.y / 2, x.center.z + x.size.z / 2};
        if (x.shape == water::ExcluderShape::Mesh) {
            if (field == nullptr) return;
            const float low[3] = {field->lo.x, field->lo.y, field->lo.z}, high[3] = {field->hi.x, field->hi.y, field->hi.z}, at[3] = {x.center.x, x.center.y, x.center.z};
            for (int k = 0; k < 3; ++k) { lo[k] = at[k] + low[k]; hi[k] = at[k] + high[k]; }
        }
        const auto world = [&](float px, float py, float pz, float* o) { for (int r = 0; r < 3; ++r) o[r] = m.at(r, 0) * px + m.at(r, 1) * py + m.at(r, 2) * pz + m.at(r, 3); };
        float corner[8][3];
        for (int k = 0; k < 8; ++k) world((k & 1) != 0 ? hi[0] : lo[0], (k & 2) != 0 ? hi[1] : lo[1], (k & 4) != 0 ? hi[2] : lo[2], corner[k]);
        for (int k = 0; k < 8; ++k)
            for (const int axis : {1, 2, 4}) if ((k & axis) == 0) line(corner[k], corner[k | axis], selected ? 2.0f : 1.0f, c);
        if (x.shape != water::ExcluderShape::Mask || field == nullptr) return;
        for (const std::array<float, 4>& l : mask_border(asset, field)) {
            float a[3], b[3];
            world(x.center.x + l[0] * x.size.x, hi[1], x.center.z + l[1] * x.size.z, a);
            world(x.center.x + l[2] * x.size.x, hi[1], x.center.z + l[3] * x.size.z, b);
            line(a, b, 1.5f, c);
        }
    }
    // Water (manual 37, "Editor"): lakes' surfaces, the sea level around the camera, buoyancy points as diamonds and weather zones
    // (manual 38); the selection opaque.
    static void paint_water(Session& s, GizmoRecorder& aids, const scene::Document& doc) {
        auto floats = [](const Value* v, float* o, std::size_t n) {
            if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() < n) return;
            for (std::size_t i = 0; i < n; ++i) if (v->as_array()[i].is_number()) o[i] = static_cast<float>(v->as_array()[i].as_double());
        };
        bool chosen = false;
        auto line = [&](const float* a, const float* b, float width, ui::Color c) {
            aids.line(a, b, width, c, chosen);
        };
        auto at = [](const scene::Mat4& m, float x, float y, float z, float* o) {
            for (int r = 0; r < 3; ++r) o[r] = m.at(r, 0) * x + m.at(r, 1) * y + m.at(r, 2) * z + m.at(r, 3);
        };
        for (const scene::LocalId id : doc.all()) {
            if (concealed(s, doc, id)) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr || (!e->components.contains("Water") && !e->components.contains("Ocean") && !e->components.contains("WeatherZone") && !e->components.contains("MistSource") && !e->components.contains("Buoyant") && !e->components.contains("WaterExcluder"))) continue;
            const bool selected = aids.selection.contains(id.value);
            chosen = selected;
            const float alpha = selected ? 1.0f : 0.55f;
            const bool water = helper_shown(s, HelperKind::Water, doc, id, &aids.selection), zone = helper_shown(s, HelperKind::Zones, doc, id, &aids.selection);
            if (!water && !zone) continue;
            for (const char* type : {"Water", "Ocean", "WeatherZone", "MistSource", "Buoyant", "WaterExcluder"})
                if (e->components.contains(type)) { aids.begin(id, type); break; }
            const scene::Mat4 m = document_matrix(s, doc, id);
            if (const auto wi = e->components.find("Water"); water && wi != e->components.end()) {
                const Value* kind = wi->second.find("kind");
                if (kind == nullptr || kind->type() != core::json::Type::String || kind->as_string() == "Lake") {
                    float size[3] = {10, 2, 10};
                    floats(wi->second.find("size"), size, 3);
                    float c[4][3];
                    const float hx = size[0] / 2, hz = size[2] / 2, top = size[1] / 2;
                    at(m, -hx, top, -hz, c[0]); at(m, hx, top, -hz, c[1]); at(m, hx, top, hz, c[2]); at(m, -hx, top, hz, c[3]);
                    for (int i = 0; i < 4; ++i) line(c[i], c[(i + 1) % 4], selected ? 2.0f : 1.0f, ui::Color::rgba(0.3f, 0.65f, 1.0f, alpha));
                }
            }
            if (water && e->components.contains("Ocean")) {
                aids.follows_camera = true;
                const float y = m.at(1, 3), cx = std::round(s.camera.x / 10) * 10, cz = std::round(s.camera.z / 10) * 10;
                for (const float r : {25.0f, 100.0f}) {
                    const float c[4][3] = {{cx - r, y, cz - r}, {cx + r, y, cz - r}, {cx + r, y, cz + r}, {cx - r, y, cz + r}};
                    for (int i = 0; i < 4; ++i) line(c[i], c[(i + 1) % 4], 1.0f, ui::Color::rgba(0.2f, 0.5f, 0.95f, alpha * 0.8f));
                }
            }
            if (const auto di = e->components.find("WaterExcluder"); water && di != e->components.end()) paint_dry(di->second, m, alpha, selected, line);
            if (const auto zi = e->components.find("WeatherZone"); zone && zi != e->components.end()) paint_zone(zi->second, m, alpha, selected, line);
            if (const auto mi = e->components.find("MistSource"); zone && mi != e->components.end()) paint_mist(mi->second, m, alpha, selected, line);
            if (const auto bi = e->components.find("Buoyant"); water && bi != e->components.end()) {
                const Value* pts = bi->second.find("points");
                if (pts == nullptr || pts->type() != core::json::Type::Array) continue;
                for (const Value& p : pts->as_array()) {
                    float local[3] = {0, 0, 0}, w[3];
                    floats(p.find("position"), local, 3);
                    at(m, local[0], local[1], local[2], w);
                    aids.point(w, GizmoKind::Diamond, 50.0f, 2.5f, 8.0f, ui::Color::rgba(0.2f, 0.9f, 0.95f, alpha), selected);
                }
            }
        }
    }
    // The navigation view (manual 47, "Editor"): polygons tinted by area, tile borders, open border edges in red, links as arcs with
    // red ends off the mesh and handles on selected ones, obstacle footprints.
    static ui::Color area_color(std::uint8_t area, float alpha) {
        if (area == 63) return ui::Color::rgba(0.25f, 0.62f, 0.95f, alpha);
        const float h = std::fmod(static_cast<float>(area) * 0.618034f, 1.0f) * 6.0f;
        const float f = h - std::floor(h), q = 1 - f;
        const float rgb[6][3] = {{1, f, 0}, {q, 1, 0}, {0, 1, f}, {0, q, 1}, {f, 0, 1}, {1, 0, q}};
        const float* c = rgb[static_cast<int>(h) % 6];
        return ui::Color::rgba(0.25f + 0.65f * c[0], 0.25f + 0.65f * c[1], 0.25f + 0.65f * c[2], alpha);
    }
    // the last traversal.query: rays, edge, clearance, landing and targets, green for an action, red for a refusal
    static void paint_traversal(Session& s, Aids& aids) {
        const TraversalOverlay* o = helper_kind_on(s, HelperKind::Traversal) ? traversal_overlay(s) : nullptr;
        if (o == nullptr) return;
        const ui::Color c = o->refused ? ui::Color::rgba(0.95f, 0.35f, 0.3f, 1) : ui::Color::rgba(0.35f, 0.9f, 0.5f, 1);
        for (std::size_t i = 0; i + 1 < o->lines.size(); i += 2) {
            const float a[3] = {o->lines[i].x, o->lines[i].y, o->lines[i].z}, b[3] = {o->lines[i + 1].x, o->lines[i + 1].y, o->lines[i + 1].z};
            aids.line(a, b, 2.0f, c, false);
        }
    }
    static void paint_navmesh(Session& s, Aids& aids, const scene::Document& doc) {
        const Projector& pr = aids.pr;
        const NavOverlay* drawn = navigation_overlay(s, doc);
        if (drawn == nullptr) return;
        const NavOverlay& o = *drawn;
        std::vector<ui::MeshVertex> verts;
        std::vector<std::uint32_t> indices;
        for (const NavOverlay::Polygon& p : o.polygons) {
            const auto base = static_cast<std::uint32_t>(verts.size());
            bool ok = p.count >= 3;
            for (std::uint32_t k = 0; ok && k < p.count; ++k) {
                const schema::Vec3& v = o.corners[p.first + k];
                float sx = 0, sy = 0, depth = 0;
                ok = pr.project(v.x, v.y, v.z, sx, sy, depth);
                verts.push_back(ui::MeshVertex{sx, sy, 0, 0, area_color(p.area, 0.32f)});
            }
            if (!ok) { verts.resize(base); continue; }
            for (std::uint32_t k = 2; k < p.count; ++k) indices.insert(indices.end(), {base, base + k - 1, base + k});
        }
        if (!indices.empty()) aids.out.mesh(verts, indices, 0);
        auto line = [&](const schema::Vec3& a, const schema::Vec3& b, float width, const ui::Color& c, bool selected) {
            const float pa[3] = {a.x, a.y, a.z}, pb[3] = {b.x, b.y, b.z};
            aids.line(pa, pb, width, c, selected);
        };
        auto lines = [&](const std::vector<schema::Vec3>& pts, float width, ui::Color c) {
            for (std::size_t i = 0; i + 1 < pts.size(); i += 2) line(pts[i], pts[i + 1], width, c, false);
        };
        lines(o.tile_lines, 1, ui::Color::rgba(0.7f, 0.72f, 0.76f, 0.5f));
        lines(o.edge_lines, 1, ui::Color::rgba(0.3f, 0.6f, 0.95f, 0.35f));
        lines(o.wall_lines, 1.5f, ui::Color::rgba(0.2f, 0.45f, 0.85f, 0.9f));
        lines(o.open_lines, 2, ui::Color::rgba(0.95f, 0.25f, 0.2f, 1));
        lines(o.obstacle_lines, 1.5f, ui::Color::rgba(0.95f, 0.7f, 0.2f, 0.9f));
        const ui::Color ok_color = ui::Color::rgba(0.35f, 0.9f, 0.45f, 1), off_color = ui::Color::rgba(0.95f, 0.25f, 0.2f, 1);
        for (const NavOverlay::Link& l : o.links) {
            // a parabola between the ends, a quarter of its length high
            const float dx = l.end.x - l.start.x, dz = l.end.z - l.start.z;
            const float rise = 0.25f * std::sqrt(dx * dx + dz * dz);
            constexpr int kSegments = 16;
            schema::Vec3 prev = l.start;
            const ui::Color arc = l.start_ok && l.end_ok ? ok_color : off_color;
            for (int i = 1; i <= kSegments; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(kSegments);
                const schema::Vec3 p{l.start.x + dx * t, l.start.y + (l.end.y - l.start.y) * t + 4 * rise * t * (1 - t), l.start.z + dz * t};
                line(prev, p, l.selected ? 2.0f : 1.5f, arc, l.selected);
                prev = p;
            }
            for (const bool end : {false, true}) {
                const schema::Vec3& v = end ? l.end : l.start;
                float px, py, pz;
                if (!pr.project(v.x, v.y, v.z, px, py, pz)) continue;
                const float size = l.selected ? 10.0f : std::clamp(50.0f / pz, 3.0f, 7.0f);
                aids.dot(px, py, pz, size, (end ? l.end_ok : l.start_ok) ? ok_color : off_color, l.selected);
            }
        }
    }
    // Occlusion cells as orange boxes and portals as their apertures, open green and shut red (manual 15, "Cells and portals").
    static void paint_cells(Session& s, GizmoRecorder& aids, const scene::Document& doc) {
        auto number = [](const Value& v, std::size_t i, float fallback) {
            return v.type() == core::json::Type::Array && v.as_array().size() > i && v.as_array()[i].is_number() ? static_cast<float>(v.as_array()[i].as_double()) : fallback;
        };
        for (const scene::LocalId id : doc.all()) {
            if (concealed(s, doc, id) || !helper_shown(s, HelperKind::Cells, doc, id, &aids.selection)) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            const auto cell = e->components.find("OcclusionCell");
            const auto portal = e->components.find("OcclusionPortal");
            if (cell == e->components.end() && portal == e->components.end()) continue;
            aids.begin(id, cell != e->components.end() ? "OcclusionCell" : "OcclusionPortal");
            const bool selected = aids.selection.contains(id.value);
            const float alpha = selected ? 1.0f : 0.55f;
            const scene::Mat4 m = document_matrix(s, doc, id);
            auto world = [&](float x, float y, float z, float* o) { for (int r = 0; r < 3; ++r) o[r] = m.at(r, 0) * x + m.at(r, 1) * y + m.at(r, 2) * z + m.at(r, 3); };
            if (cell != e->components.end()) {
                const Value* he = cell->second.find("half_extents");
                const float h[3] = {he != nullptr ? number(*he, 0, 1) : 1.0f, he != nullptr ? number(*he, 1, 1) : 1.0f, he != nullptr ? number(*he, 2, 1) : 1.0f};
                const ui::Color c = ui::Color::rgba(1.0f, 0.6f, 0.15f, alpha);
                for (int k = 0; k < 12; ++k) {
                    // the twelve edges: axis k / 4, the other two axes' signs from k % 4
                    const int axis = k / 4, u = (axis + 1) % 3, v = (axis + 2) % 3;
                    float p0[3], p1[3], a[3], b[3];
                    p0[axis] = -h[axis]; p1[axis] = h[axis];
                    p0[u] = p1[u] = (k & 1) != 0 ? h[u] : -h[u];
                    p0[v] = p1[v] = (k & 2) != 0 ? h[v] : -h[v];
                    world(p0[0], p0[1], p0[2], a);
                    world(p1[0], p1[1], p1[2], b);
                    aids.line(a, b, 1, c, selected);
                }
            }
            if (portal != e->components.end()) {
                const Value* pts = portal->second.find("points");
                const Value* open = portal->second.find("open");
                const bool is_open = open == nullptr || open->type() != core::json::Type::Bool || open->as_bool();
                std::vector<std::array<float, 2>> local;
                if (pts != nullptr && pts->type() == core::json::Type::Array)
                    for (const Value& p : pts->as_array()) local.push_back({number(p, 0, 0), number(p, 1, 0)});
                if (local.size() == 2) local = {local[0], {local[1][0], local[0][1]}, local[1], {local[0][0], local[1][1]}};
                const ui::Color c = is_open ? ui::Color::rgba(0.3f, 0.9f, 0.4f, alpha) : ui::Color::rgba(0.95f, 0.25f, 0.2f, alpha);
                for (std::size_t i = 0; i < local.size() && local.size() >= 3; ++i) {
                    float a[3], b[3];
                    world(local[i][0], local[i][1], 0, a);
                    world(local[(i + 1) % local.size()][0], local[(i + 1) % local.size()][1], 0, b);
                    aids.line(a, b, 2, c, selected);
                }
            }
        }
    }
    // Colliders as wireframes (manual 35, "Editor"): the primitive shapes from the document while editing, every shape physics
    // built while playing; triggers in cyan, the selection opaque.
    static void paint_colliders(Session& s, GizmoRecorder& aids, const scene::Document& doc) {
        constexpr std::size_t kMaxEdges = 60000;
        std::size_t edges = 0;
        bool chosen = false;
        auto line = [&](const float* a, const float* b, ui::Color c) { if (edges++ < kMaxEdges) aids.line(a, b, 1, c, chosen); };
        auto floats = [](const Value* v, float* o, std::size_t n) {
            if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() < n) return;
            for (std::size_t i = 0; i < n; ++i) if (v->as_array()[i].is_number()) o[i] = static_cast<float>(v->as_array()[i].as_double());
        };
        for (const scene::LocalId id : doc.all()) {
            if (concealed(s, doc, id)) continue;
            const scene::Entity* e = doc.find(id);
            if (e == nullptr) continue;
            if (s.camera.mode_2d || (e->components.contains("Body2D") && s.overlays && s.view_overlays.colliders_2d)) continue;
            const auto ci = e->components.find("Collider");
            if (ci == e->components.end() || !helper_shown(s, HelperKind::Colliders, doc, id, &aids.selection)) continue;
            aids.begin(id, "Collider");
            const Value& c = ci->second;
            const Value* trig = c.find("trigger");
            const bool trigger = trig != nullptr && trig->type() == core::json::Type::Bool && trig->as_bool();
            const bool selected = aids.selection.contains(id.value);
            chosen = selected;
            const float alpha = selected ? 1.0f : 0.55f;
            const ui::Color color = trigger ? ui::Color::rgba(0.3f, 0.85f, 0.95f, alpha) : ui::Color::rgba(0.35f, 0.9f, 0.45f, alpha);
            if (s.playing() && s.world() != nullptr) {
                const ecs::Entity pe = s.play_entity(id);
                std::vector<schema::Vec3> tris;
                if (!pe.valid() || !physics::shape_triangles(*s.world(), pe, tris)) continue;
                for (std::size_t t = 0; t + 2 < tris.size(); t += 3)
                    for (std::size_t k = 0; k < 3; ++k) {
                        const schema::Vec3& a = tris[t + k];
                        const schema::Vec3& b = tris[t + (k + 1) % 3];
                        const float pa[3] = {a.x, a.y, a.z}, pb[3] = {b.x, b.y, b.z};
                        line(pa, pb, color);
                    }
                continue;
            }
            const Value* sh = c.find("shape");
            const std::string shape = sh != nullptr && sh->type() == core::json::Type::String ? sh->as_string() : "Box";
            float size[3] = {1, 1, 1}, center[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1};
            floats(c.find("size"), size, 3);
            floats(c.find("center"), center, 3);
            floats(c.find("rotation"), q, 4);
            const scene::Mat4 m = document_matrix(s, doc, id);
            // a point of the shape's own space: rotated by the collider's rotation, moved by its centre, then the entity's matrix
            auto world = [&](float x, float y, float z, float* o) {
                const float tx = 2 * (q[1] * z - q[2] * y), ty = 2 * (q[2] * x - q[0] * z), tz = 2 * (q[0] * y - q[1] * x);
                const float rx = x + q[3] * tx + (q[1] * tz - q[2] * ty) + center[0];
                const float ry = y + q[3] * ty + (q[2] * tx - q[0] * tz) + center[1];
                const float rz = z + q[3] * tz + (q[0] * ty - q[1] * tx) + center[2];
                for (int r = 0; r < 3; ++r) o[r] = m.at(r, 0) * rx + m.at(r, 1) * ry + m.at(r, 2) * rz + m.at(r, 3);
            };
            auto seg = [&](float x0, float y0, float z0, float x1, float y1, float z1) { float a[3], b[3]; world(x0, y0, z0, a); world(x1, y1, z1, b); line(a, b, color); };
            // a circle of radius r about an axis (0 x, 1 y, 2 z) at offset h along it; arc from a0 to a1 radians
            auto ring = [&](int axis, float r, float h, float a0, float a1) {
                constexpr int kSegments = 24;
                float prev[3] = {0, 0, 0};
                for (int i = 0; i <= kSegments; ++i) {
                    const float t = a0 + (a1 - a0) * static_cast<float>(i) / kSegments, u = r * std::cos(t), v = r * std::sin(t);
                    const float p[3] = {axis == 0 ? h : u, axis == 1 ? h : (axis == 0 ? u : v), axis == 2 ? h : v};
                    if (i > 0) seg(prev[0], prev[1], prev[2], p[0], p[1], p[2]);
                    std::copy(p, p + 3, prev);
                }
            };
            const float hx = size[0] / 2, hy = size[1] / 2, hz = size[2] / 2, pi = 3.14159265f;
            if (shape == "Sphere") {
                ring(0, hx, 0, 0, 2 * pi);
                ring(1, hx, 0, 0, 2 * pi);
                ring(2, hx, 0, 0, 2 * pi);
            } else if (shape == "Cylinder" || shape == "Capsule") {
                const float r = hx, half = shape == "Capsule" ? std::max(0.0f, hy - r) : hy;
                ring(1, r, half, 0, 2 * pi);
                ring(1, r, -half, 0, 2 * pi);
                for (const float a : {0.0f, pi / 2, pi, 1.5f * pi}) seg(r * std::cos(a), -half, r * std::sin(a), r * std::cos(a), half, r * std::sin(a));
                if (shape == "Capsule") {
                    for (const int axis : {0, 2}) {
                        // the caps: half circles in the planes through the axis
                        constexpr int kSegments = 12;
                        for (const float side : {1.0f, -1.0f})
                            for (int i = 0; i < kSegments; ++i) {
                                const float t0 = pi * static_cast<float>(i) / kSegments, t1 = pi * static_cast<float>(i + 1) / kSegments;
                                const float a0 = r * std::cos(t0), b0 = side * (half + r * std::sin(t0)), a1 = r * std::cos(t1), b1 = side * (half + r * std::sin(t1));
                                if (axis == 0) seg(a0, b0, 0, a1, b1, 0); else seg(0, b0, a0, 0, b1, a1);
                            }
                    }
                }
            } else if (shape == "Box") {
                for (int i = 0; i < 4; ++i) {
                    const float sx = (i & 1) ? hx : -hx, sz = (i & 2) ? hz : -hz;
                    seg(sx, -hy, sz, sx, hy, sz);
                    seg(-hx, (i & 1) ? hy : -hy, sz, hx, (i & 1) ? hy : -hy, sz);
                    seg(sx, (i & 2) ? hy : -hy, -hz, sx, (i & 2) ? hy : -hy, hz);
                }
            }
        }
    }
    // Without a graphics backend: the greybox results flat-shaded and sorted far to near.
    static void paint_csg(Session& s, ui::DrawList& out, const Projector& pr) {
        const CsgPreview& cp = csg_preview(s);
        static constexpr float kPalette[6][3] = {{0.72f, 0.72f, 0.72f}, {0.80f, 0.45f, 0.30f}, {0.35f, 0.55f, 0.80f}, {0.45f, 0.70f, 0.40f}, {0.85f, 0.75f, 0.35f}, {0.60f, 0.45f, 0.75f}};
        struct Tri { float depth; ui::MeshVertex v[3]; };
        std::vector<Tri> tris;
        const float lx = 0.36f, ly = 0.86f, lz = 0.36f;  // light from above, a little to the side
        for (const CsgPreviewCombine& c : cp.combines) {
            const csg::Mesh& m = c.mesh;
            for (std::size_t si = 0; si < m.submeshes.size(); ++si) {
                const float* base = kPalette[(si < m.materials.size() ? m.materials[si] : 0) % 6];
                const std::vector<std::uint32_t>& idx = m.submeshes[si];
                for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
                    float w[3][3], v[3][3], sx[3], sy[3];
                    bool ok = true;
                    for (int k = 0; k < 3; ++k) {
                        const csg::Vec3& p = m.positions[idx[t + static_cast<std::size_t>(k)]];
                        const csg::Vec3d q = c.world.point({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)});
                        w[k][0] = static_cast<float>(q.x); w[k][1] = static_cast<float>(q.y); w[k][2] = static_cast<float>(q.z);
                        pr.to_view(w[k][0], w[k][1], w[k][2], v[k][0], v[k][1], v[k][2]);
                        ok = ok && pr.to_screen(v[k][0], v[k][1], v[k][2], sx[k], sy[k]);
                    }
                    if (!ok) continue;
                    // back faces: the camera space normal (x right, y up, z towards the eye) points away from the eye
                    const float ax = v[1][0] - v[0][0], ay = v[1][1] - v[0][1], az = v[0][2] - v[1][2], bx = v[2][0] - v[0][0], by = v[2][1] - v[0][1], bz = v[0][2] - v[2][2];
                    const float cnx = ay * bz - az * by, cny = az * bx - ax * bz, cnz = ax * by - ay * bx;
                    if (cnx * -v[0][0] + cny * -v[0][1] + cnz * v[0][2] <= 0) continue;
                    const float ex = w[1][0] - w[0][0], ey = w[1][1] - w[0][1], ez = w[1][2] - w[0][2], fx = w[2][0] - w[0][0], fy = w[2][1] - w[0][1], fz = w[2][2] - w[0][2];
                    float nx = ey * fz - ez * fy, ny = ez * fx - ex * fz, nz = ex * fy - ey * fx;
                    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (len < 1e-12f) continue;
                    nx /= len; ny /= len; nz /= len;
                    // lit from above per face, and a little darker with each vertex's distance so parallel faces at different depths stay apart
                    const float shade = 0.42f + 0.58f * std::max(0.0f, nx * lx + ny * ly + nz * lz);
                    Tri tri{(v[0][2] + v[1][2] + v[2][2]) / 3, {}};
                    for (int k = 0; k < 3; ++k) {
                        const float lit = shade * (1.0f - std::min(0.35f, 0.025f * v[k][2]));
                        tri.v[k] = ui::MeshVertex{sx[k], sy[k], 0, 0, ui::Color::rgba(base[0] * lit, base[1] * lit, base[2] * lit, 1)};
                    }
                    tris.push_back(tri);
                }
            }
        }
        std::sort(tris.begin(), tris.end(), [](const Tri& a, const Tri& b) { return a.depth > b.depth; });
        std::vector<ui::MeshVertex> verts;
        std::vector<std::uint32_t> indices;
        verts.reserve(tris.size() * 3);
        indices.reserve(tris.size() * 3);
        for (const Tri& t : tris) for (const ui::MeshVertex& mv : t.v) { indices.push_back(static_cast<std::uint32_t>(verts.size())); verts.push_back(mv); }
        if (!verts.empty()) out.mesh(verts, indices, 0);
    }
    // Vertex snapping: the selection's vertex by the pointer, and the one it stands on.
    void paint_vertices(Session& s, ui::DrawList& out, const Projector& pr, const ui::Rect& r) const {
        const VertexMarks m = vertex_marks(s, r.width, r.height, last_x_ - r.x, last_y_ - r.y, gizmo_handle_ == GizmoHandle::Vertex);
        const auto square = [&](const float at[3], float half, const ui::Color& c) {
            float x = 0, y = 0, d = 0;
            const float w[4] = {2, 2, 2, 2};
            if (pr.project(at[0], at[1], at[2], x, y, d)) out.border(ui::Rect{x - half, y - half, half * 2, half * 2}, c, w, nullptr);
        };
        if (m.held) square(m.at, 5, ui::Color::rgba(1, 0.75f, 0.2f, 1));
        if (m.target) square(m.to, 8, ui::Color::rgba(0.35f, 0.9f, 0.45f, 1));
    }
    // Subtract and intersect brushes as wireframes, the selected brush in the accent.
    static void paint_csg_brushes(Session& s, GizmoRecorder& aids) {
        const scene::Document* doc = s.active() != nullptr ? s.active()->doc.get() : nullptr;
        for (const CsgPreviewBrush& b : csg_preview(s).brushes) {
            if (doc != nullptr && concealed(s, *doc, b.brush)) continue;
            const bool selected = aids.selection.contains(b.brush.value);
            if (!selected && b.operation == csg::CsgBrushOp::Add) continue;
            aids.begin(b.brush, "CsgBrush");
            const ui::Color col = selected ? ui::Color::rgba(1, 0.75f, 0.2f, 1) : b.operation == csg::CsgBrushOp::Subtract ? ui::Color::rgba(0.95f, 0.5f, 0.35f, 0.9f) : ui::Color::rgba(0.45f, 0.8f, 1, 0.9f);
            for (const std::array<csg::Vec3d, 2>& e : b.edges) {
                const float a[3] = {static_cast<float>(e[0].x), static_cast<float>(e[0].y), static_cast<float>(e[0].z)}, c[3] = {static_cast<float>(e[1].x), static_cast<float>(e[1].y), static_cast<float>(e[1].z)};
                aids.line(a, c, selected ? 2.0f : 1.0f, col, selected);
            }
        }
    }
public:
    static void record(GizmoRecorder& r, bool* follows) {
        if (!follows) { paint_csg_brushes(r.s, r); return; }
        paint_colliders(r.s, r, r.doc);
        paint_cells(r.s, r, r.doc);
        paint_splines(r.s, r, r.doc);
        paint_ar(r.s, r, r.doc);
        paint_water(r.s, r, r.doc);
        paint_camera_rigs(r.s, r, r.doc);
        paint_character_volumes(r.s, r, r.doc);
        paint_joints(r.s, r, r.doc);
        *follows = r.follows_camera;
    }
private:
    // The last plain click that picked: its point, the view it was made in, and what it selected.
    struct Click {
        float x = 0, y = 0;
        Camera camera;
        std::string document;
        scene::LocalId shown;
    };
    std::shared_ptr<Click> click_ = std::make_shared<Click>();
    // a click into a chunk whose document is closed selects once that is read
    void note_click(Session& s) {
        *click_ = {down_x_, down_y_, s.camera, {}, {}};
        scene_view(s).after_pick([&s, noted = std::weak_ptr<Click>(click_)] {
            const std::shared_ptr<Click> click = noted.lock();
            if (click == nullptr || s.active() == nullptr || s.selection().size() != 1) return;
            click->document = s.active()->name;
            click->shown = s.primary();
        });
    }
    // A further click on the same point of the same view selects the next object under it, after the last one the first again.
    bool picks_behind(Session& s, const ui::Rect& r) {
        const Camera &a = click_->camera, &b = s.camera;
        const bool same_view = a.x == b.x && a.y == b.y && a.z == b.z && a.yaw == b.yaw && a.pitch == b.pitch && a.fov == b.fov && a.orthographic == b.orthographic && a.ortho_size == b.ortho_size;
        if (!click_->shown.valid() || !same_view || std::fabs(down_x_ - click_->x) + std::fabs(down_y_ - click_->y) > 3) return false;
        if (s.active() == nullptr || s.active()->name != click_->document || s.selection() != std::vector<scene::LocalId>{click_->shown}) return false;
        const float k = scene_view(s).scale();
        const auto pixel = [k](float at) { return Value(static_cast<double>(std::floor(std::max(0.0f, at) * k))); };
        const CommandResult seen = s.run("viewport.pick", obj({{"x", pixel(down_x_ - r.x)}, {"y", pixel(down_y_ - r.y)}, {"mode", Value("none")}, {"through", Value(true)}}));
        const Value* under = seen.ok ? seen.value.find("under") : nullptr;
        if (under == nullptr || under->as_array().size() < 2) return false;
        const Array& all = under->as_array();
        std::size_t at = 0;
        while (at < all.size() && (all[at].find("id")->as_string() != click_->shown.str() || all[at].find("document")->as_string() != click_->document)) ++at;
        const Value next = all[at < all.size() ? (at + 1) % all.size() : 0];
        if (gizmo_dragged_) s.take_back(drag_began_);  // the press trembled on a handle: no drag
        const std::string document = next.find("document")->as_string(), id = next.find("id")->as_string();
        if (document != click_->document) {
            const Session::AtOnce now(s);  // the selection is made in that scene
            (void)s.run("scene.activate", obj({{"name", Value(document)}}));
        }
        (void)s.run("selection.set", obj({{"ids", Value(Array{Value(id)})}, {"primary", Value(id)}}));
        click_->document = document;
        click_->shown = scene::LocalId::parse(id);
        return true;
    }
    // Left click picks (shift adds, command toggles), a left drag on empty space draws a marquee, a drag on a selected entity edits it;
    // the right button looks around and flies with W A S D Q E, Alt and the left button orbit the pivot, the middle button pans, the wheel dollies.
    void pointer(Session& s, ui::Element& e, const ui::PointerEventRef& ev) {
        const ui::Rect r = e.box().world;
        SceneView& view = scene_view(s);
        // a press that ends without its release (the canvas left the window, the window lost focus): the drag ends and picks nothing
        if (!field_drag_.empty()) {
            if (ev.kind == "up" && ev.button != 1) return;
            if (ev.kind == "down") return;
            if (ev.kind == "escape" || ev.kind == "cancel" || ev.kind == "up") {
                field_drag_.clear();
                finish_field_drag(s);
                if (ev.kind == "up") {
                    view.drag_held = drag_ = gizmo_dragged_ = false;
                    s.set_pointer_drag_active(false);
                    clear_scene_2d_snap_guides(s);
                    s.flush_world_rehome(true);
                    e.mark_paint_dirty();
                    return;
                }
            }
        }
        if (ev.kind == "escape") {
            view.drag_held = false;
            s.set_pointer_drag_active(false);
            if (view_tools(s).escape()) { e.mark_paint_dirty(); return; }
            (void)scene_gizmo_pointer_up(s);
            (void)tile_palette(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height);
            clear_scene_2d_snap_guides(s);
            s.take_back(drag_began_);
            drag_ = marquee_ = moved_ = gizmo_dragged_ = duplicate_on_drag_ = link_drag_ = false;
            gizmo_handle_ = GizmoHandle::None;
            drag_entity_ = {};
            e.mark_layout_dirty();
            return;
        }
        // another button changes nothing in a stroke: no camera, no menu, and the tool gets its release
        const bool strokes = !drag_ && stroking(s);
        if ((ev.kind == "down" || ev.kind == "up") && ev.button != view_tools(s).held_button() && strokes) return;
        if (ev.kind == "up" && (ev.button == 1 || !scene_gizmo_dragging(s))) view.drag_held = false;  // another button leaves a held light handle
        if (ev.kind == "cancel") {
            (void)viewport_annotate_state(s).desk.draft.marks.cancel_drag();
            view.drag_held = false;
            if (s.tool == "spline") (void)spline_tool_pointer(s, ev, ev.x - r.x, ev.y - r.y, r.width, r.height);  // the tool's held drag ends too
            (void)scene_tools(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height);
            (void)view_tools(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height);
            (void)object_brush(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height);
            (void)tile_palette(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height);
            clear_scene_2d_snap_guides(s);
            const bool had_drag = gizmo_dragged_ || drag_entity_.valid();
            s.set_pointer_drag_active(false);
            if (had_drag) s.flush_world_rehome(true);
            if (drag_button_ == 2 || camera_ == CameraDrag::Look) { view.fly = FlyKeys{}; view.pan_2d = false; }
            drag_ = marquee_ = gizmo_dragged_ = false;
            gizmo_handle_ = GizmoHandle::None;
            orient_pressed_ = OrientationHit::None;
            drag_entity_ = {};
            (void)scene_gizmo_pointer_up(s);
            if (TerrainEditing* t = view.terrain_editing(); t != nullptr) t->lose_release();  // a stroke keeps what it painted
            e.mark_paint_dirty();
            return;
        }
        if (viewport_annotate_state(s).active) { annotate_pointer(s, e, ev); return; }
        if (orient_pressed_ != OrientationHit::None && !s.camera.mode_2d) {
            const OrientationHit oh = s.overlays ? orientation_gizmo_hit(s.camera, r, ev.x, ev.y) : OrientationHit::None;
            if (ev.kind == "move") {
                if (oh != orient_hot_) { orient_hot_ = oh; e.mark_paint_dirty(); }
                return;
            }
            if (ev.kind == "up") {
                const OrientationHit pressed = std::exchange(orient_pressed_, OrientationHit::None);
                orient_hot_ = oh;
                if (oh == pressed) {
                    if (pressed == OrientationHit::Center) (void)s.run("view.projection", obj({{"toggle", Value(true)}}));
                    else if (const std::string_view ax = orientation_hit_axis_name(pressed); !ax.empty()) (void)s.run("view.axis", obj({{"axis", Value(std::string(ax))}}));
                    if (ui::Element* btn = e.parent() != nullptr ? e.parent()->find("viewport-projection") : nullptr) {
                        shown_orient_label_ = orientation_gizmo_label(s.camera);
                        shown_orient_ortho_ = s.camera.orthographic;
                        shown_orient_on_ = s.overlays;
                        btn->set_text(shown_orient_label_);
                        btn->set_attribute("class", orient_label_class(s.overlays, s.camera.orthographic));
                    }
                }
                e.mark_paint_dirty();
                return;
            }
        }
        if (s.overlays && !s.camera.mode_2d && !drag_ && !strokes) {
            const OrientationHit oh = orientation_gizmo_hit(s.camera, r, ev.x, ev.y);
            if (ev.kind == "move") {
                if (oh != orient_hot_) { orient_hot_ = oh; e.mark_paint_dirty(); }
                if (oh != OrientationHit::None) {
                    if (hot_ != GizmoHandle::None) { hot_ = GizmoHandle::None; e.mark_paint_dirty(); }
                    return;
                }
            } else if (ev.kind == "down" && ev.button == 1 && oh != OrientationHit::None) {
                orient_pressed_ = orient_hot_ = oh;
                e.mark_paint_dirty();
                return;
            }
        }
        if (ev.kind == "down" && ev.button == 1 && eyedropper_click(s, "scene", static_cast<double>((ev.x - r.x) * view.scale()), static_cast<double>((ev.y - r.y) * view.scale()))) { e.mark_layout_dirty(); return; }
        // the camera's press goes before the tools', but for the right button a tool asked for; a gizmo handle under it goes before the camera's
        if (ev.kind == "down") camera_ = strokes ? CameraDrag::None : camera_of(pointer_action(s, id(), s.tool, ev));
        const bool to_tools = !drag_ && ev.kind != "wheel" && (ev.kind != "down" || camera_ == CameraDrag::None || view_tools(s).takes_right(ev));
        if (s.tool == "terrain" && (ev.kind != "down" || to_tools) && pointer_terrain(s, e, ev, r)) return;
        if (s.tool == "spline" && to_tools && spline_tool_pointer(s, ev, ev.x - r.x, ev.y - r.y, r.width, r.height)) { e.mark_paint_dirty(); return; }
        if (to_tools && scene_tools(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height)) { e.mark_paint_dirty(); return; }
        if (to_tools && view_tools(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height)) { view.drag_held = view_tools(s).pressed(); e.mark_paint_dirty(); return; }
        if (to_tools && object_brush(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height)) { e.mark_paint_dirty(); return; }
        if (to_tools && tile_palette(s).pointer(ev, ev.x - r.x, ev.y - r.y, r.width, r.height)) { e.mark_paint_dirty(); return; }
        // another button changes nothing while a light's handle is held: it neither looks around nor opens the menu
        if ((ev.kind == "down" || ev.kind == "up") && ev.button != 1 && scene_gizmo_dragging(s)) return;
        if (ev.kind == "down") {
            drag_ = true; last_x_ = down_x_ = ev.x; last_y_ = down_y_ = ev.y; moved_ = false;
            drag_button_ = ev.button;
            down_shift_ = ev.shift; down_toggle_ = ev.ctrl; down_alt_ = ev.alt;
            drag_entity_ = {};
            marquee_ = false;
            if (camera_ == CameraDrag::Look) (s.camera.mode_2d ? view.pan_2d : view.fly.active) = true;
            if (ev.button == 2) view.fly.menu_press = true;
            gizmo_handle_ = GizmoHandle::None;
            gizmo_dragged_ = false;
            duplicate_on_drag_ = false;
            const bool plain = !ev.alt && camera_ == CameraDrag::None;
            link_drag_ = ev.button == 1 && plain && pick_link_handle(s, r.width, r.height, ev.x - r.x, ev.y - r.y, link_handle_);
            if (link_drag_) {
                // an end on the entity's own origin leaves the click to the gizmo there: the select tool drags it
                float origin[3];
                if (const OpenDocument* open = s.active(); open != nullptr) entity_position(s, *open->doc, link_handle_.id, origin);
                const schema::Vec3& at = link_handle_.world;
                const bool on_origin = std::hypot(at.x - origin[0], at.y - origin[1], at.z - origin[2]) < 1e-3f;
                link_drag_ = !on_origin || gizmo_pick(s, gizmo_frame(s, r.width, r.height), r.width, r.height, ev.x - r.x, ev.y - r.y) == GizmoHandle::None;
            }
            if (ev.button == 1) drag_began_ = s.edit_mark();
            if (link_drag_) { view.drag_held = true; e.mark_layout_dirty(); return; }
            if (ev.button == 1) {
                // a gizmo handle first (Alt on a handle drags copies); a CSG brush's body drags with the grid snapping of chapter 34
                gizmo_handle_ = view.vertex_snap && !s.selection().empty() ? GizmoHandle::Vertex : gizmo_pick(s, gizmo_frame(s, r.width, r.height), r.width, r.height, ev.x - r.x, ev.y - r.y);
                if (gizmo_handle_ == GizmoHandle::None && plain && s.tool != "hand") {
                    if (const auto bound = field_handle_at(s, r.width, r.height, ev.x - r.x, ev.y - r.y)) {
                        finish_field_drag(s);
                        field_drag_ = bound->name;
                        view.drag_held = true;
                        e.mark_paint_dirty();
                        return;
                    }
                }
                if (gizmo_handle_ == GizmoHandle::None && plain && s.tool != "hand" && scene_gizmo_pointer_down(s, r, ev.x, ev.y)) { view.drag_held = true; e.mark_paint_dirty(); return; }
                duplicate_on_drag_ = ev.alt && gizmo_handle_ != GizmoHandle::None && !component_handle(gizmo_handle_);
                if (gizmo_handle_ == GizmoHandle::None && plain && (s.tool == "move" || s.tool == "scale")) {
                    const scene::LocalId hit = pick_entity(s, r, ev.x, ev.y);
                    const OpenDocument* d = s.active();
                    const scene::Entity* ent = d != nullptr && hit.valid() ? d->doc->find(hit) : nullptr;
                    if (ent != nullptr && ent->components.contains("CsgBrush") && std::find(s.selection().begin(), s.selection().end(), hit) != s.selection().end()) drag_entity_ = hit;
                }
            }
            drag_raw_valid_ = false;
            view.drag_held = gizmo_handle_ != GizmoHandle::None || drag_entity_.valid();
            e.mark_paint_dirty();
            return;
        }
        if (ev.kind == "up" && link_drag_) {
            // a moved link handle ends in one nav.link.set; a refusal names its reason in the console
            if (moved_) { const CommandResult set = end_link_drag(s); if (!set.ok) s.log(core::Severity::Warning, "navigation", set.error); }
            link_drag_ = false;
            drag_ = false;
            e.mark_layout_dirty();
            return;
        }
        if (ev.kind == "up") {
            if (scene_gizmo_pointer_up(s)) { drag_ = false; e.mark_paint_dirty(); return; }
            const float k = view.scale();
            const std::string mode = down_toggle_ ? "toggle" : down_shift_ ? "add" : "replace";
            if (drag_ && !moved_ && drag_button_ == 1 && s.tool != "hand" && !down_alt_ && camera_ == CameraDrag::None && mode == "replace" && picks_behind(s, r)) {
                s.set_pointer_drag_active(false);
                view.fly = FlyKeys{};
                gizmo_handle_ = GizmoHandle::None;
                gizmo_dragged_ = drag_ = marquee_ = false;
                drag_entity_ = {};
                e.mark_paint_dirty();
                return;
            }
            if (drag_ && marquee_) {
                const float x0 = std::max(0.0f, std::min(down_x_, ev.x) - r.x), y0 = std::max(0.0f, std::min(down_y_, ev.y) - r.y);
                const float w = std::max(1.0f, std::fabs(ev.x - down_x_)), h = std::max(1.0f, std::fabs(ev.y - down_y_));
                (void)s.run("viewport.pick", obj({{"x", Value(static_cast<double>(std::floor(x0 * k)))}, {"y", Value(static_cast<double>(std::floor(y0 * k)))},
                    {"rect_width", Value(static_cast<double>(std::ceil(w * k)))}, {"rect_height", Value(static_cast<double>(std::ceil(h * k)))}, {"mode", Value(mode)}}));
            } else if (drag_ && !moved_ && drag_button_ == 1 && s.tool != "hand" && !down_alt_ && camera_ == CameraDrag::None && gizmo_handle_ == GizmoHandle::None) {
                const bool picked = s.run("viewport.pick", obj({{"x", Value(static_cast<double>(std::floor(std::max(0.0f, ev.x - r.x) * k)))}, {"y", Value(static_cast<double>(std::floor(std::max(0.0f, ev.y - r.y) * k)))}, {"mode", Value(mode)}})).ok;
                if (picked && mode == "replace") note_click(s);
            }
            clear_scene_2d_snap_guides(s);
            s.set_pointer_drag_active(false);
            if (gizmo_handle_ != GizmoHandle::None && gizmo_dragged_) {
                if (drag_pending(s)) drag_gizmo(s, r, last_x_, last_y_, false);  // the release stands on the mesh, not on its bounds
                s.flush_world_rehome(true);
            }
            if (drag_entity_.valid()) s.flush_world_rehome(true);
            if (drag_button_ == 2 || camera_ == CameraDrag::Look) { view.fly = FlyKeys{}; view.pan_2d = false; }
            gizmo_handle_ = GizmoHandle::None;
            gizmo_dragged_ = false;
            drag_ = false;
            marquee_ = false;
            drag_entity_ = {};
            e.mark_paint_dirty();
            return;
        }
        if (ev.kind == "wheel") {
            if (s.camera.mode_2d) {
                const float px = ev.x - r.x, py = ev.y - r.y;
                const float h = std::max(1.0f, r.height);
                if (game_pixels_active(s)) {
                    const float dpi = std::max(0.5f, view.scale());
                    const std::uint32_t px_w = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(std::max(1.0f, r.width) * dpi)), 8u, 8192u);
                    const std::uint32_t px_h = std::clamp<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::round(h * dpi)), 8u, 8192u);
                    const GamePixelsCamera gp0 = game_pixels_camera(s, px_w, px_h);
                    if (gp0.active) {
                        const float old_scale = (2.0f * gp0.view_camera.ortho_size) / h;
                        const float wx = gp0.view_camera.x + (px - r.width * 0.5f) * old_scale;
                        const float wy = gp0.view_camera.y + (h * 0.5f - py) * old_scale;
                        const int cur_mult = std::max(1, core::saturate_cast<int>(std::round(gp0.scale)));
                        const int next_mult = std::clamp(cur_mult + (ev.wheel_y > 0 ? 1 : -1), 1, 16);
                        s.view_game_pixels_zoom = next_mult;
                        const GamePixelsCamera gp1 = game_pixels_camera(s, px_w, px_h);
                        const float new_scale = (2.0f * gp1.view_camera.ortho_size) / h;
                        s.camera.x = wx - (px - r.width * 0.5f) * new_scale;
                        s.camera.y = wy - (h * 0.5f - py) * new_scale;
                        s.camera_flew();
                        e.mark_paint_dirty();
                        return;
                    }
                }
                const float old_scale = (2.0f * s.camera.ortho_size) / h;
                const float wx = s.camera.x + (px - r.width * 0.5f) * old_scale;
                const float wy = s.camera.y + (h * 0.5f - py) * old_scale;
                const float factor = ev.wheel_y > 0 ? (1.0f / 1.15f) : 1.15f;
                s.camera.ortho_size = std::clamp(s.camera.ortho_size * factor, 0.05f, 5000.0f);
                const float new_scale = (2.0f * s.camera.ortho_size) / h;
                s.camera.x = wx - (px - r.width * 0.5f) * new_scale;
                s.camera.y = wy - (h * 0.5f - py) * new_scale;
                s.camera_flew();
                e.mark_paint_dirty();
                return;
            }
            if (s.camera.orthographic) {
                const float factor = ev.wheel_y > 0 ? (1.0f / 1.15f) : 1.15f;
                s.camera.ortho_size = std::clamp(s.camera.ortho_size * factor, 0.05f, 5000.0f);
                s.camera_flew();
                e.mark_paint_dirty();
                return;
            }
            // dolly along the view, a tenth of the way to the pivot per notch, at least 5 cm
            const float step = std::max(0.05f, s.camera.focus * 0.1f) * (ev.wheel_y > 0 ? 1.0f : -1.0f);
            float rt[3], up[3], fw[3];
            camera_axes(s.camera, rt, up, fw);
            s.camera.x += fw[0] * step; s.camera.y += fw[1] * step; s.camera.z += fw[2] * step;
            s.camera.focus = std::max(0.05f, s.camera.focus - step);
            s.camera_flew();
            e.mark_paint_dirty();
            return;
        }
        if (ev.kind == "move" && !drag_) {
            last_x_ = ev.x; last_y_ = ev.y;
            rest_ = 0;
            if (view.vertex_snap) e.mark_paint_dirty();
            // the handle under the pointer lights up
            const GizmoHandle hot = gizmo_pick(s, gizmo_frame(s, r.width, r.height), r.width, r.height, ev.x - r.x, ev.y - r.y);
            std::string field;
            if (hot == GizmoHandle::None && s.tool != "hand")
                if (const auto bound = field_handle_at(s, r.width, r.height, ev.x - r.x, ev.y - r.y)) field = bound->name;
            if (field_hot_ != field) { field_hot_ = std::move(field); e.mark_paint_dirty(); }
            const bool light_hot_changed = scene_gizmo_hover(s, r, ev.x, ev.y, field_hot_.empty() && hot == GizmoHandle::None && s.tool != "hand");
            if (hot != hot_ || light_hot_changed) { hot_ = hot; e.mark_paint_dirty(); }
            return;
        }
        if (ev.kind == "move" && drag_) {
            const float dx = ev.x - last_x_, dy = ev.y - last_y_;
            last_x_ = ev.x; last_y_ = ev.y;
            if (std::fabs(ev.x - down_x_) + std::fabs(ev.y - down_y_) > 3) moved_ = true;
            if (link_drag_) {
                if (moved_) drag_link_handle(s, link_handle_, r.width, r.height, ev.x - r.x, ev.y - r.y);
                e.mark_layout_dirty();
                return;
            }
            if (scene_gizmo_dragging(s)) { if (moved_) (void)scene_gizmo_pointer_drag(s, r, ev.x, ev.y); e.mark_paint_dirty(); return; }
            if (!field_drag_.empty() && !moved_) return;
            if (gizmo_handle_ != GizmoHandle::None || !field_drag_.empty()) {
                if (duplicate_on_drag_ && !moved_) return;
                if (duplicate_on_drag_) { duplicate_on_drag_ = false; if (!s.run("entity.duplicate").ok) { gizmo_handle_ = GizmoHandle::None; return; } }
                gizmo_dragged_ = true;
                s.set_pointer_drag_active(true);
                drag_gizmo(s, r, ev.x, ev.y, true);
                e.mark_paint_dirty();
                return;
            }
            if (drag_entity_.valid()) { s.set_pointer_drag_active(true); drag_transform(s, dx, dy, ev.shift); return; }
            if (s.camera.mode_2d && (camera_ != CameraDrag::None || (drag_button_ == 1 && s.tool == "hand"))) {
                const Camera ec = effective_scene_camera(s, r.width, r.height);
                const float f = 2.0f * ec.ortho_size / std::max(1.0f, r.height);
                s.camera.x -= dx * f;
                s.camera.y += dy * f;
                s.camera_flew();
            } else if (camera_ == CameraDrag::Orbit) {
                (void)s.run("view.orbit", obj({{"yaw", Value(static_cast<double>(dx) * 0.01)}, {"pitch", Value(static_cast<double>(-dy) * 0.01)}}));
            } else if (camera_ == CameraDrag::Look) {
                (void)s.run("view.fly", obj({{"yaw", Value(static_cast<double>(dx) * 0.005)}, {"pitch", Value(static_cast<double>(-dy) * 0.005)}}));
            } else if (camera_ == CameraDrag::Zoom) {
                zoom(s, 1.0f + std::clamp(dy, -80.0f, 80.0f) * 0.01f);
            } else if (camera_ == CameraDrag::Pan || (drag_button_ == 1 && s.tool == "hand")) {
                // the pivot's plane follows the pointer: a point there moves with it
                const float f = s.camera.orthographic ? 2.0f * s.camera.ortho_size / std::max(1.0f, r.height)
                                                      : 2.0f * std::tan(s.camera.fov * 3.14159265f / 360) * s.camera.focus / std::max(1.0f, r.height);
                float rt[3], up[3], fw[3];
                camera_axes(s.camera, rt, up, fw);
                s.camera.x += -rt[0] * dx * f + up[0] * dy * f;
                s.camera.y += -rt[1] * dx * f + up[1] * dy * f;
                s.camera.z += -rt[2] * dx * f + up[2] * dy * f;
                s.camera_flew();
            } else if (drag_button_ == 1 && moved_) {
                marquee_ = view.drag_held = true;
            } else {
                return;
            }
            e.mark_paint_dirty();
        }
    }
    // What the camera does with a held button (the mouse actions camera.*).
    enum class CameraDrag : std::uint8_t { None, Look, Orbit, Pan, Zoom };
    static CameraDrag camera_of(std::string_view action) noexcept {
        return action == "camera.look" ? CameraDrag::Look : action == "camera.orbit" ? CameraDrag::Orbit : action == "camera.pan" ? CameraDrag::Pan : action == "camera.zoom" ? CameraDrag::Zoom : CameraDrag::None;
    }
    // The pivot stays and its distance, or the orthographic view's size, becomes `factor` times what it was.
    static void zoom(Session& s, float factor) {
        if (s.camera.orthographic) s.camera.ortho_size = std::clamp(s.camera.ortho_size * factor, 0.05f, 5000.0f);
        else {
            const float focus = std::max(0.05f, s.camera.focus * factor), step = s.camera.focus - focus;
            float rt[3], up[3], fw[3];
            camera_axes(s.camera, rt, up, fw);
            s.camera.x += fw[0] * step; s.camera.y += fw[1] * step; s.camera.z += fw[2] * step;
            s.camera.focus = focus;
        }
        s.camera_flew();
    }
    // The terrain tool: a left drag paints, with Shift it raises for lower and lowers for raise, or takes flatten's height from the ground.
    bool pointer_terrain(Session& s, ui::Element& e, const ui::PointerEventRef& ev, const ui::Rect& r) {
        TerrainEditing* editing = scene_view(s).terrain_editing();
        if (editing == nullptr || drag_ || (ev.kind == "down" && (ev.button != 1 || ev.alt)) || ev.kind == "wheel") return false;
        TerrainBrush& b = terrain_brush(s);
        TerrainPoint at;
        const bool hit = editing->point_at(ev.x - r.x, ev.y - r.y, r.width, r.height, at);
        b.hover = hit;
        if (hit) b.at = at;
        e.mark_paint_dirty();
        if (b.copy.active) { (void)editing->copy_pointer(ev.kind, ev.x - r.x, ev.y - r.y, r.width, r.height, ev.ctrl); return true; }
        if (b.region()) return pointer_outline(s, *editing, ev, r, hit, at);
        if (ev.kind == "down") {
            if (!hit) return true;
            if (b.brush == terrain::Brush::Flatten && ev.shift) { (void)s.run("terrain.brush", obj({{"height", Value(static_cast<double>(at.y))}})); return true; }
            std::string error;
            ground_width_ = pen_width(ev);
            if (!editing->begin_drag(at, ev.shift || ev.eraser, error, ground_width_)) s.log(core::Severity::Warning, "editor", "terrain: " + error);
            return true;
        }
        if (!editing->dragging()) return ev.kind == "move";
        // a pen that lifts presses no more: the last place has the width before it
        if (ev.kind != "up") ground_width_ = pen_width(ev);
        if (hit) editing->aim(at, ground_width_);
        if (ev.kind == "up") (void)editing->end_drag();
        return true;
    }
    // A click sets a corner, on the first corner it closes the ring; a drag draws the ring and closes it at its release.
    bool pointer_outline(Session& s, TerrainEditing& editing, const ui::PointerEventRef& ev, const ui::Rect& r, bool hit, const TerrainPoint& at) {
        constexpr float kLassoPoints = 6, kClosePoints = 10;
        TerrainOutline& o = terrain_brush(s).outline;
        if (ev.kind == "down") {
            o.pressed = hit;
            o.lasso = false;
            outline_x_ = ev.x; outline_y_ = ev.y;
            outline_from_ = at;
            return true;
        }
        if (ev.kind == "move") {
            if (!o.pressed || !hit || std::fabs(ev.x - outline_x_) + std::fabs(ev.y - outline_y_) < kLassoPoints) return true;
            if (!o.lasso) editing.outline_add(outline_from_);
            o.lasso = true;
            outline_x_ = ev.x; outline_y_ = ev.y;
            editing.outline_add(at);
            return true;
        }
        if (!std::exchange(o.pressed, false)) return true;
        if (o.lasso) { (void)editing.outline_close(); return true; }
        const Projector pr{r.x + r.width / 2, r.y + r.height / 2, r.width, r.height, s.camera};
        float x, y, depth;
        const bool first = o.open.points.size() >= 3 && pr.project(o.open.drape.front().x, o.open.drape.front().y, o.open.drape.front().z, x, y, depth) && std::hypot(ev.x - x, ev.y - y) <= kClosePoints;
        if (first) (void)editing.outline_close();
        else editing.outline_add(outline_from_);
        return true;
    }
    float outline_x_ = 0, outline_y_ = 0;
    float ground_width_ = 1;
    TerrainPoint outline_from_;
    // The gizmo's drag from where the press began to a window point; `live` while the pointer may still move.
    void drag_gizmo(Session& s, const ui::Rect& r, float x, float y, bool live) {
        (void)s.run("gizmo.drag", obj({{"handle", Value(field_drag_.empty() ? handle_name(gizmo_handle_) : std::string_view(field_drag_))}, {"x0", Value(static_cast<double>(down_x_ - r.x))}, {"y0", Value(static_cast<double>(down_y_ - r.y))},
            {"x", Value(static_cast<double>(x - r.x))}, {"y", Value(static_cast<double>(y - r.y))}, {"width", Value(static_cast<double>(r.width))}, {"height", Value(static_cast<double>(r.height))},
            {"snap", Value(down_toggle_)}, {"symmetric", Value(down_shift_)}, {"live", Value(live)}}));
    }
    // a drag on a selected CSG brush with the move or scale tool: one property.set per pointer move, merged into one undo step
    void drag_transform(Session& s, float dx, float dy, bool vertex_snap) {
        const DeferWorldRehomeScope defer_rehome(s, true);
        OpenDocument* d = s.active();
        const scene::Entity* ent = d != nullptr ? d->doc->find(drag_entity_) : nullptr;
        if (ent == nullptr) return;
        const auto tr = ent->components.find("Transform");
        const auto brush = ent->components.find("CsgBrush");
        if (tr == ent->components.end() || brush == ent->components.end()) return;
        const bool merge = drag_raw_valid_;  // each drag is a step of its own
        const auto set_on = [&](const char* type, const char* field, std::initializer_list<double> values) { Array a; for (const double v : values) a.emplace_back(v); (void)s.run("property.set", obj({{"id", Value(drag_entity_.str())}, {"type", Value(type)}, {"field", Value(field)}, {"value", Value(std::move(a))}, {"merge", Value(merge)}})); };
        drag_brush(s, *d->doc, *ent, tr->second, brush->second, dx, dy, vertex_snap, set_on);
    }
    // A brush drag snaps: move to the grid step over the ground plane (shift: its nearest vertex onto the nearest vertex of another brush
    // of the combine), scale changes the brush size in grid steps instead of the Transform scale.
    template <typename Set>
    void drag_brush(Session& s, const scene::Document& doc, const scene::Entity& ent, const Value& transform, const Value& brush, float dx, float dy, bool vertex_snap, const Set& set_on) {
        const double step = csg_preview(s).grid;
        if (!drag_raw_valid_) {
            const Value* p = transform.find("position");
            const Value* z = brush.find("size");
            for (std::size_t i = 0; i < 3; ++i) { drag_raw_[i] = p != nullptr && p->as_array().size() > i ? p->as_array()[i].as_double() : 0.0; drag_size_[i] = z != nullptr && z->as_array().size() > i ? z->as_array()[i].as_double() : 1.0; }
            drag_raw_valid_ = true;
        }
        if (s.tool == "scale") {
            const double f = std::max(0.01, 1.0 + static_cast<double>(dx) * 0.01);
            for (double& v : drag_size_) v = std::max(step, v * f);
            set_on("CsgBrush", "size", {std::max(step, csg::snap(drag_size_[0], step)), std::max(step, csg::snap(drag_size_[1], step)), std::max(step, csg::snap(drag_size_[2], step))});
            return;
        }
        const float cy = std::cos(s.camera.yaw), sy = std::sin(s.camera.yaw);
        drag_raw_[0] += static_cast<double>(cy * dx) * 0.02;
        drag_raw_[2] += static_cast<double>(sy * dx) * 0.02 - static_cast<double>(dy) * 0.02;
        double p[3] = {csg::snap(drag_raw_[0], step), drag_raw_[1], csg::snap(drag_raw_[2], step)};
        if (vertex_snap) {
            // the brush at the raw position, its vertex nearest to any other brush vertex moves onto it when within half a metre
            csg::CsgBrush b;
            (void)csg::read_brush(doc, ent.id, b);
            const csg::Mat4d parent = ent.parent.valid() ? csg::to_mat4d(prefab_world_matrix(s, doc, ent.parent)) : csg::Mat4d::identity();
            double rot[4] = {0, 0, 0, 1}, scl[3] = {1, 1, 1};
            if (const Value* r = transform.find("rotation"); r != nullptr && r->as_array().size() == 4) for (std::size_t i = 0; i < 4; ++i) rot[i] = r->as_array()[i].as_double();
            if (const Value* k = transform.find("scale"); k != nullptr && k->as_array().size() == 3) for (std::size_t i = 0; i < 3; ++i) scl[i] = k->as_array()[i].as_double();
            const csg::Mat4d world = parent * csg::Mat4d::trs({drag_raw_[0], drag_raw_[1], drag_raw_[2]}, {static_cast<float>(rot[0]), static_cast<float>(rot[1]), static_cast<float>(rot[2]), static_cast<float>(rot[3])}, {scl[0], scl[1], scl[2]});
            const std::vector<csg::Vec3d> mine = csg::brush_world_vertices(b, world);
            const std::vector<csg::Vec3d> targets = csg_snap_targets(s, csg::combine_of(doc, ent.id), ent.id);
            double best = 0.25;
            csg::Vec3d off{};
            bool found = false;
            for (const csg::Vec3d& t : targets) for (const csg::Vec3d& v : mine) { const double dd = (t.x - v.x) * (t.x - v.x) + (t.y - v.y) * (t.y - v.y) + (t.z - v.z) * (t.z - v.z); if (dd < best) { best = dd; off = {t.x - v.x, t.y - v.y, t.z - v.z}; found = true; } }
            if (found) { const csg::Vec3d local = parent.inverse().direction(off); p[0] = drag_raw_[0] + local.x; p[1] = drag_raw_[1] + local.y; p[2] = drag_raw_[2] + local.z; }
        }
        set_on("Transform", "position", {p[0], p[1], p[2]});
    }
    struct ChunkOrigin {
        bool has = false;
        scene::WorldSpace space = scene::WorldSpace::Geodetic;
        core::Vec3d ecef{}, frame{};
        bool operator==(const ChunkOrigin& o) const noexcept {
            return has == o.has && space == o.space && ecef.x == o.ecef.x && ecef.y == o.ecef.y && ecef.z == o.ecef.z &&
                   frame.x == o.frame.x && frame.y == o.frame.y && frame.z == o.frame.z;
        }
    };
    struct ChunkGround { int rank = 0; std::vector<float> y; };
    ChunkOrigin chunk_origin_;
    std::map<std::uint32_t, ChunkGround> chunk_ground_;  // by chunk, the ground along its border
    std::uint32_t chunk_turn_ = 0;
    bool drag_ = false, moved_ = false, marquee_ = false;
    CameraDrag camera_ = CameraDrag::None;  // of the press that is held
    bool down_shift_ = false, down_toggle_ = false, down_alt_ = false;
    SceneDrop drop_;
    bool duplicate_on_drag_ = false;  // an Alt press on a gizmo handle: the drag's first move duplicates the selection
    std::string field_hot_, field_drag_;
    GizmoHandle gizmo_handle_ = GizmoHandle::None, hot_ = GizmoHandle::None;  // the handle dragged, the handle under the pointer
    std::vector<PlacedLabel> zone_tags_, shown_tags_;             // the zone names the last paint placed, and those the tags show
    std::uint64_t audio_seen_ = 0;
    OrientationHit orient_hot_ = OrientationHit::None, orient_pressed_ = OrientationHit::None;
    std::string shown_orient_label_;
    bool shown_orient_ortho_ = false, shown_orient_on_ = true;
    bool gizmo_dragged_ = false;
    Session::EditMark drag_began_;
    float down_x_ = 0, down_y_ = 0;
    bool drag_raw_valid_ = false;
    double drag_raw_[3] = {0, 0, 0}, drag_size_[3] = {1, 1, 1};
    int drag_button_ = 0;
    float prepared_for_ = 0;              // seconds the renderer's shaders have been compiling
    std::string prepared_note_;           // what the line says of it
    std::string play_note_;
    std::uint64_t marks_shown_ = 0;
    player::annotate::Mark mark_shown_;
    float shown_speed_ = 0, note_ = 0;  // the fly speed the bar shows; seconds its note in the view stays
    bool note_on_ = false;
    std::string library_note_;
    std::pair<bool, std::size_t> fitted_to_{false, ~std::size_t{0}};  // what the fly speed was fitted to: a streamed world, the drawn instances
    std::uint64_t painted_edits_ = 0;  // the edit count the canvas was painted for
    std::uint64_t tile_palette_rev_ = 0;
    float last_x_ = 0, last_y_ = 0;
    float rest_ = -1;  // seconds the pointer has rested over the canvas, -1 once that was used
    scene::LocalId drag_entity_;
    bool link_drag_ = false;  // a NavLink end handle is dragged
    LinkHandle link_handle_;
};

class ProfilerPanel : public Panel {
    bool show_extensions_ = false, has_extensions_ = false;
    std::uint64_t extension_revision_ = 0;

    void extensions(Session& s, ui::Element& root) {
        const auto& code = editor_code(s);
        extension_revision_ = code.revision;
        auto& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        auto& back = add_child(bar, "Button", "profiler-back", "", "Back to Profiler");
        back.on_click = [this](ui::Element&) { show_extensions_ = false; dirty = true; };
        add_child(bar, "Label", "", "jage-grow", "Editor extensions since load");
        auto& list = add_child(root, "ScrollView", "profiler-extension-list", "jage-grow");
        if (code.entries.empty()) add_child(list, "Label", "", "jage-dim", "No editor extensions are loaded.");
        std::size_t n = 0;
        for (const Value& entry : code.entries) {
            const auto& name = entry.find("name")->as_string();
            const auto& state = entry.find("state")->as_string();
            const bool enabled = state == "enabled";
            const std::string id = "profiler-extension-" + std::to_string(++n);
            auto& row = add_child(list, "VisualElement", id, "jage-row");
            add_child(row, "Label", id + "-name", "jage-grow", name + " (" + state + ")");
            auto& button = add_child(row, "Button", id + "-toggle", "", enabled ? "Disable" : "Enable");
            button.set_enabled(state != "faulted");
            button.on_click = [&s, name, enabled](ui::Element&) {
                (void)s.run(enabled ? "extension.disable" : "extension.enable", obj({{"name", Value(name)}}));
            };
            char line[160];
            std::snprintf(line, sizeof line, "Calls %lld    Time %.3f ms    GC Alloc %lld bytes", static_cast<long long>(entry.find("calls")->as_int()),
                          static_cast<double>(entry.find("time_ns")->as_int()) / 1e6, static_cast<long long>(entry.find("bytes")->as_int()));
            add_child(list, "Label", id + "-counts", "jage-dim", line);
            if (state == "faulted") {
                const auto& fault = entry.find("fault")->as_string();
                auto& note = add_child(list, "Label", id + "-fault", "jage-console--error", fault.substr(0, fault.find('\n')));
                note.set_attribute("tooltip", fault);
            }
        }
    }

    struct Browser {
        std::shared_ptr<ProfileTimeline> current = std::make_shared<ProfileTimeline>();
        std::vector<std::string> paths;
        std::string project, seen, filter;
        bool changed = false;
        std::uint64_t revision = 0;
    };
    std::shared_ptr<Browser> browser_ = std::make_shared<Browser>();
    static platform::FileDialogDesc dialog() {
        static constexpr platform::FileFilter filters[] = {{"Profiler recording", "jprof"}};
        platform::FileDialogDesc d{};
        d.title = "Profiler recording";
        d.default_name = "Recording.jprof";
        d.filters = filters;
        return d;
    }
    void open(Session& s, std::string path, Session::ProfilerView request = {}) {
        if (!s.has_project() || s.background_running("profiler-open")) return;
        struct Load {
            std::vector<std::string> paths;
            std::shared_ptr<ProfileTimeline> next = std::make_shared<ProfileTimeline>();
            std::string error;
        };
        auto load = std::make_shared<Load>();
        const std::string project = s.project_folder();
        std::string error;
        const auto work = [load, project, path, request] {
            load->paths = platform::play_recordings(project);
            if (path.empty() && load->paths.empty()) return;
            const std::string file = path.empty() ? load->paths.front() : path;
            platform::Recording recording;
            if (!platform::read_recording(file, recording, load->error)) return;
            if (std::find(load->paths.begin(),load->paths.end(),file) == load->paths.end()) load->paths.insert(load->paths.begin(),file);
            load->next->view = request.view == "memory" ? 2 : request.view == "frames" ? 1 : 0;
            load->next->adopt(std::move(recording),file);
            if (request.to && (request.from || request.to < 86'400'000'000'000LL)) load->next->select(request.from,request.to);
            if (!request.filter.empty()) load->next->filter(request.filter);
            if (!request.baseline.empty()) {
                platform::Recording baseline;
                if (!platform::read_recording(request.baseline,baseline,load->error)) return;
                load->next->comparison = platform::compare_recordings(baseline,load->next->data);
                load->next->comparing = true;
            }
        };
        const auto done = [load, project, request, browser = browser_](Session& owner) {
            if (!owner.has_project() || owner.project_folder() != project) return;
            if (!load->error.empty()) { owner.log(core::Severity::Warning,"profiler",load->error); return; }
            browser->paths = std::move(load->paths);
            browser->current = load->next;
            browser->filter = request.filter;
            owner.profiler_view.path = load->next->path;
            owner.profiler_capture = browser->current;
            owner.profiler_files = browser->paths;
            owner.profiler_error.clear();
            browser->changed = true;
        };
        if (!s.start_background("profiler-open","Reading profiler recording",work,done,error)) s.log(core::Severity::Warning,"profiler",error);
    }
    void save_file(Session& s) {
        auto desc = dialog();
        desc.title = "Recorded logs may contain full paths and account names.";
        ask_files(s, platform::FileDialogKind::Save, desc, [current = browser_->current](Session& to, const std::vector<std::string>& paths) { save_to(to,paths.front(),current); });
    }
    static void save_to(Session& s, const std::string& path, decltype(Browser::current) current) {
        auto ok = std::make_shared<bool>(false);
        std::string error;
        if (!s.start_background("profiler-save","Saving profiler recording",
                [ok,path,current = std::move(current)] { *ok = platform::save_recording(path,current->data); },
                [ok,path](Session& owner) { owner.log(*ok ? core::Severity::Info : core::Severity::Error,"profiler",(*ok ? "Saved " : "Cannot save ") + path); },
                error)) s.log(core::Severity::Warning,"profiler",error);
    }
public:
    std::string_view id() const noexcept override { return "profiler"; }
    void build(Session& s, ui::Element& root) override {
        has_extensions_ = !editor_code(s).entries.empty();
        if (show_extensions_) { extensions(s, root); return; }
        auto& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        if (has_extensions_) {
            auto& button = add_child(bar, "Button", "profiler-extensions", "", "Extensions");
            button.on_click = [this](ui::Element&) { show_extensions_ = true; dirty = true; };
        }
        auto& recorder = platform::play_recorder();
        auto& cap = add_child(bar, "Button", "profiler-capture", "", recorder.busy() ? "Stop" : "Record");
        cap.on_click = [this,&s](ui::Element&) {
            auto& writer = platform::play_recorder();
            if (writer.busy()) writer.finish();
            else if (!s.has_project() || !writer.start(s.project_folder(),false)) s.log(core::Severity::Warning,"profiler","Cannot start recording");
            dirty = true;
        };
        auto& automatic = add_child(bar,"Toggle","profiler-auto","","Record every Play start");
        automatic.set_checked(s.record_play_starts);
        automatic.on_change = [&s](ui::Element& el) { s.record_play_starts = el.checked(); };
        auto& files = add_child(bar,"Dropdown","profiler-recordings","");
        files.set_inline_style("width: 250px; flex-grow: 0; flex-shrink: 0;");
        std::string choices;
        std::size_t selected = 0;
        for (std::size_t i=0;i<browser_->paths.size();++i) {
            const auto leaf = platform::file_name(browser_->paths[i]);
            std::string caption(leaf);
            const bool play_file = leaf.starts_with("play-");
            const auto prefix = play_file ? 5u : 8u;
            if ((play_file || leaf.starts_with("capture-")) && leaf.ends_with(".jprof") && leaf.size() == prefix+25) {
                std::int64_t wall = 0;
                const auto* last = leaf.data()+prefix+19;
                const auto parsed = std::from_chars(leaf.data()+prefix,last,wall);
                if (parsed.ec == std::errc{} && parsed.ptr == last && wall > 0) {
                    char stamp[20]{};
                    platform::format_local(wall,stamp);
                    constexpr const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
                    const int month = (stamp[5]-'0')*10 + stamp[6]-'0';
                    if (month >= 1 && month <= 12)
                        caption = (play_file ? "Play start, " : "Recording, ") + std::string(stamp+8,2) + " " + months[month-1] + " " + std::string(stamp+11,8);
                }
            }
            ui::append_choice(choices,caption);
            if (browser_->paths[i] == browser_->current->path) selected = i;
        }
        files.set_attribute("choices",choices);
        files.set_selected_index(selected);
        files.on_change = [this,&s](ui::Element& el) {
            const auto i = el.selected_index();
            if (i < browser_->paths.size()) open(s,browser_->paths[i]);
        };
        auto& compare = add_child(bar,"Button","profiler-compare","","Compare");
        compare.set_checked(browser_->current->comparing);
        compare.on_click = [this,&s](ui::Element&) {
            if (browser_->current->comparing) { browser_->current->comparing = false; dirty = true; return; }
            if (browser_->current->path.empty()) { s.log(core::Severity::Warning,"profiler","Open a recording first"); return; }
            ask_files(s, platform::FileDialogKind::Open, dialog(), [this](Session& to, const std::vector<std::string>& paths) {
                if (browser_->current->path.empty()) return;
                Session::ProfilerView request;
                request.baseline = paths.front();
                open(to,browser_->current->path,request);
            });
        };
        int mode = 0;
        for (const char* title : {"Play start","Frames","Memory"}) {
            auto& tab = add_child(bar,"Button","profiler-mode-"+std::to_string(mode),browser_->current->view == mode ? "jage-seg jage-seg--on" : "jage-seg",title);
            tab.set_checked(browser_->current->view == mode);
            tab.on_click = [this,mode](ui::Element&) {
                browser_->current->view = mode;
                browser_->current->fit();
                dirty = true;
            };
            ++mode;
        }
        add_child(bar,"VisualElement","","jage-grow");
        auto& load = add_child(bar,"Button","profiler-open","","Open");
        load.on_click = [this,&s](ui::Element&) {
            ask_files(s, platform::FileDialogKind::Open, dialog(), [this](Session& to, const std::vector<std::string>& paths) { open(to,paths.front()); });
        };
        auto& save = add_child(bar, "Button", "profiler-save", "", "Save");
        save.set_attribute("tooltip","Check the log for full paths and account names before sharing a recording.");
        save.on_click = [this,&s](ui::Element&) {
            if (!browser_->current->path.empty()) { save_file(s); return; }
            if (!s.has_project()) { s.log(core::Severity::Warning, "editor", "Save capture: no project open"); return; }
            std::string out, refused;
            if (!s.cache_file("capture.json", out, refused)) { s.log(core::Severity::Error, "profiler", "Cannot save cache/capture.json: " + refused); return; }
            const auto write = [out] { return platform::create_directories(std::string(platform::parent_path(out))) && platform::save_profile(out); };
            const auto say = [out](Session& in, bool saved) { in.log(saved ? core::Severity::Info : core::Severity::Error, "profiler", (saved ? "Saved " : "Cannot save ") + out); };
            if (!s.in_window()) { say(s, write()); return; }
            // before a person the file is written beside the window's frames
            const auto saved = std::make_shared<std::atomic<bool>>(false);
            if (!s.start_background("profiler-capture", "Save capture", [write, saved] { saved->store(write(), std::memory_order_release); }, [say, saved](Session& in) { say(in, saved->load(std::memory_order_acquire)); }, refused))
                s.log(core::Severity::Error, "profiler", "Cannot save " + out + ": " + refused);
        };
        auto& canvas = add_child(root, "Canvas", "profiler-canvas", "jage-grow jage-viewport");
        canvas.set_takes_wheel(true);
        canvas.on_pointer = [this](ui::Element& el,const ui::PointerEventRef& e) { browser_->current->pointer(e); el.mark_paint_dirty(); };
        canvas.on_paint = [this](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
            if (!browser_->current->path.empty()) browser_->current->paint(out,r);
            else paint(out,r);
        };
        auto& summary_label = add_child(root,"Label","profiler-summary","jage-dim",summary());
        if (!browser_->current->path.empty()) summary_label.set_inline_property("display","none");
        auto& search = add_child(canvas,"TextField","profiler-filter","",browser_->filter);
        search.set_inline_style("position: absolute; display: none;");
        auto& hint = add_child(canvas,"Label","profiler-filter-hint","jage-dim","Filter steps and zones");
        hint.set_picking(false);
        hint.set_inline_style("position: absolute; display: none;");
        search.on_change = [this](ui::Element& el) {
            browser_->filter = el.text();
            browser_->current->filter(el.text());
            if (auto* timeline = el.parent()) timeline->mark_paint_dirty();
        };
        auto& show = add_child(canvas,"Button","profiler-log","","Show in log");
        show.set_inline_style("position: absolute; display: none;");
        show.on_click = [this,&s](ui::Element&) {
            ConsoleView v;
            v.search = browser_->current->log;
            v.clear_on_play = s.console_view.clear_on_play;
            s.set_console_view(std::move(v));
            (void)s.run("window.show",obj({{"panel",Value("console")}}));
        };
        if (!browser_->current->path.empty()) return;
        // the diagnostic counters and the frame data below the timeline
        const core::DiagnosticCounts counts = core::diagnostic_counts();
        add_child(root, "Label", "", "jage-dim", "diagnostics: " + std::to_string(counts.warning) + " warnings, " + std::to_string(counts.error) + " errors");
        add_child(root, "Label", "profiler-animation", "jage-dim", animation_budget());
        add_child(root, "Label", "profiler-glyphs", "jage-dim", glyph_pages());
        add_child(root, "Label", "profiler-counters", "jage-dim", counters());
    }
    void tick(Session& s, ui::Element& root, float) override {
        const auto& code = editor_code(s);
        if (show_extensions_) {
            if (extension_revision_ != code.revision) dirty = true;
            return;
        }
        if (has_extensions_ != !code.entries.empty()) dirty = true;
        const auto& recorder = platform::play_recorder();
        const std::string project = s.has_project() ? s.project_folder() : std::string();
        if (browser_->project != project) {
            browser_ = std::make_shared<Browser>();
            browser_->project = project;
            if (!recorder.busy() && !s.profiler_view.revision) open(s,{});
            dirty = true;
        }
        if (browser_->revision != s.profiler_view.revision && !s.background_running("profiler-open")) {
            browser_->revision = s.profiler_view.revision;
            browser_->seen = recorder.path();
            if (s.profiler_capture) {
                browser_->current = s.profiler_capture;
                browser_->paths = s.profiler_files;
                browser_->filter = s.profiler_view.filter;
                dirty = true;
            } else open(s,s.profiler_view.path,s.profiler_view);
        }
        if (!recorder.busy() && browser_->seen != recorder.path() && !s.background_running("profiler-open")) {
            browser_->seen = recorder.path();
            if (recorder.result() == platform::RecordingEnd::WriteError)
                s.log(core::Severity::Error,"profiler","Recording stopped because the file could not be written");
            else if (!project.empty() && recorder.path().starts_with(platform::join(project,"cache/profiler/"))) open(s,recorder.path());
            dirty = true;
        }
        if (browser_->changed) { browser_->changed = false; dirty = true; }
        if (auto* a = root.find("profiler-auto")) a->set_checked(s.record_play_starts);
        if (auto* b = root.find("profiler-capture")) b->set_text(recorder.busy() ? "Stop" : "Record");
        if (!browser_->current->path.empty()) {
            place_controls(root);
            if (auto* l = root.find("profiler-summary")) l->set_text(platform::file_name(browser_->current->path));
            return;
        }
        capture_ = core::capture();
        zones_.assign(capture_.zones.begin(), capture_.zones.end());
        if (auto* c = root.find("profiler-canvas")) c->mark_paint_dirty();
        if (auto* l = root.find("profiler-summary")) l->set_text(summary());
        if (auto* g = root.find("profiler-glyphs")) g->set_text(glyph_pages());
        if (auto* a = root.find("profiler-animation")) a->set_text(animation_budget());
        if (auto* k = root.find("profiler-counters")) k->set_text(counters());
    }
    // the first picture of a rebuild has the filter and the log's button where the one before had them
    void restored(Session&, ui::Element& root) override {
        if (browser_->current->path.empty() || root.document() == nullptr) return;
        (void)root.document()->update(0);
        place_controls(root);
    }
private:
    void place_controls(ui::Element& root) {
        const auto place = [&](std::string_view name, const ui::Rect& rect) {
            auto* element = root.find(name);
            if (!element) return;
            element->set_inline_property("display",rect.width > 0 ? "flex" : "none");
            if (rect.width <= 0) return;
            const auto px = [](float n) { return std::to_string(std::round(n)) + "px"; };
            element->set_inline_property("left",px(rect.x));
            element->set_inline_property("top",px(rect.y));
            element->set_inline_property("width",px(rect.width));
            element->set_inline_property("height",px(rect.height));
        };
        if (const auto* c = root.find("profiler-canvas")) {
            auto box = browser_->current->filter_box(c->box().world);
            place("profiler-filter",box);
            box.x += 8;
            box.y += 3;
            box.width = browser_->filter.empty() ? std::max(0.f,box.width-16) : 0;
            place("profiler-filter-hint",box);
        }
        place("profiler-log",browser_->current->log_button);
    }
    std::string animation_budget() const {
        std::uint64_t frame = 0;
        for (const auto& c : capture_.counters) if (c.name == "anim-pose-ns") frame = std::max(frame, c.frame);
        std::int64_t budget = 0, reserved = 0, elapsed = 0, posed = 0, interpolated = 0, hidden = 0, postponed = 0;
        bool seen = false;
        for (const auto& c : capture_.counters) {
            if (c.frame != frame || c.subsystem != "animation") continue;
            if (c.name == "anim-pose-ns") { elapsed = c.value; seen = true; }
            if (c.name == "anim-budget-us") budget = c.value;
            if (c.name == "anim-reserved-us") reserved = c.value;
            if (c.name == "animators-posed") posed = c.value;
            if (c.name == "anim-interpolated") interpolated = c.value;
            if (c.name == "anim-hidden") hidden = c.value;
            if (c.name == "anim-postponed") postponed = c.value;
        }
        if (!seen) return "Animation has no pose sample";
        return "Pose " + std::to_string(elapsed / 1000) + " us / " + (budget ? std::to_string(budget) + " us" : "unlimited") +
               (budget && elapsed > budget * 1000 ? " (over)" : "") + ", reserved " + std::to_string(reserved) + " us, evaluated " +
               std::to_string(posed) + ", interpolated " + std::to_string(interpolated) + ", hidden " + std::to_string(hidden) +
               ", postponed " + std::to_string(postponed);
    }
    std::string summary() const { return std::to_string(zones_.size()) + " zones, " + std::to_string(capture_.threads) + " threads, frame " + std::to_string(capture_.frame); }
    std::string glyph_pages() const {
        if (capture_.counters.empty()) return "glyph pages: no data this frame";
        std::uint64_t frame = 0;
        for (const core::CounterSample& c : capture_.counters) frame = std::max(frame, c.frame);
        bool seen = false;
        std::int64_t total = 0, face_budget = 0, proc_budget = 0, refused = 0;
        std::map<std::string, std::int64_t> faces;
        for (const core::CounterSample& c : capture_.counters) {
            if (c.frame != frame || c.subsystem != "ui") continue;
            if (c.name == "ui.glyph_pages_bytes") { total = c.value; seen = true; }
            else if (c.name == "ui.glyph_pages_face_budget") { face_budget = c.value; seen = true; }
            else if (c.name == "ui.glyph_pages_process_budget") { proc_budget = c.value; seen = true; }
            else if (c.name == "ui.glyph_pages_refused") { refused = c.value; seen = true; }
            else if (c.name.size() > 20 && c.name.starts_with("ui.glyph_face.") && c.name.ends_with(".bytes")) {
                const std::string_view tag = c.name.substr(14, c.name.size() - 20);
                faces[std::string(tag)] = c.value;
                seen = true;
            }
        }
        if (!seen) return "glyph pages: no data this frame";
        std::string out = "glyph pages: " + std::to_string(total) + " / " + std::to_string(proc_budget) +
                          " B (face budget " + std::to_string(face_budget) + " B, refused " + std::to_string(refused) + ")";
        bool first = true;
        for (const auto& [tag, bytes] : faces) {
            if (bytes <= 0) continue;
            out += first ? " [" : ", ";
            out += tag + " " + std::to_string(bytes) + "/" + std::to_string(face_budget) + " B";
            first = false;
        }
        if (!first) out += "]";
        return out;
    }
    // the newest frame's counters: managed bytes per system and the GC report (manual 22)
    std::string counters() const {
        std::uint64_t frame = 0;
        for (const core::CounterSample& c : capture_.counters) frame = std::max(frame, c.frame);
        std::string out;
        for (const core::CounterSample& c : capture_.counters)
            if (c.frame == frame && !capture_.counters.empty()) out += (out.empty() ? "" : ", ") + std::string(c.subsystem) + "/" + std::string(c.name) + " " + std::to_string(c.value);
        return out.empty() ? std::string("counters: none this frame") : "counters: " + out;
    }
    void paint(ui::DrawList& out, const ui::Rect& r) {
        out.rect(r, ui::Color::rgba(0.11f, 0.12f, 0.13f, 1));
        if (zones_.empty()) return;
        core::Nanoseconds t0 = zones_.front().start, t1 = zones_.front().end;
        for (const core::Zone& z : zones_) { t0 = std::min(t0, z.start); t1 = std::max(t1, z.end); }
        if (t1 <= t0) return;
        std::uint32_t threads = 0;
        for (const core::Zone& z : zones_) threads = std::max(threads, z.thread + 1);
        const float lane = std::max(14.0f, std::min(40.0f, r.height / static_cast<float>(threads * 4)));
        const double scale = static_cast<double>(r.width - 8) / static_cast<double>(t1 - t0);
        out.push_clip(r);
        for (const core::Zone& z : zones_) {
            const float x = r.x + 4 + static_cast<float>(static_cast<double>(z.start - t0) * scale);
            const float w = std::max(1.0f, static_cast<float>(static_cast<double>(z.end - z.start) * scale));
            const float y = r.y + 4 + static_cast<float>(z.thread) * lane * 4 + static_cast<float>(std::min(z.depth, 3u)) * lane;
            const std::uint32_t hash = static_cast<std::uint32_t>(std::hash<std::string_view>{}(z.subsystem));
            const ui::Color c{0.3f + static_cast<float>(hash & 0xFF) / 512.0f, 0.3f + static_cast<float>((hash >> 8) & 0xFF) / 512.0f, 0.3f + static_cast<float>((hash >> 16) & 0xFF) / 512.0f, 1};
            out.rect(ui::Rect{x, y, w, lane - 2}, c);
        }
        out.pop_clip();
    }
    const core::ProfilerConsumer consumer_;  // an open panel reads: the profiler records and the render graphs time the GPU while it lives
    core::Capture capture_{};
    std::vector<core::Zone> zones_;
};
}  // namespace

void record_helpers(GizmoRecorder& r, bool& follows) { ViewportPanel::record(r, &follows); }
void record_brushes(GizmoRecorder& r) { ViewportPanel::record(r, nullptr); }

std::unique_ptr<Panel> make_panel(std::string_view id) {
    if (id == "viewport") return std::make_unique<ViewportPanel>();
    if (id == "profiler") return std::make_unique<ProfilerPanel>();
    if (id == "inspector") return make_inspector_panel();
    if (id.starts_with("window:")) return make_attribute_window_panel(id);
    if (id == "assets" || id == "library" || id == "settings") return make_assets_panel(id);
    if (id == "script") return make_script_panel();
    if (id == "game") return make_game_panel();
    if (id == "audio") return make_audio_panel();
    if (id == "sequencer") return make_sequencer_panel();
    if (id == "particles") return make_particle_panel();
    if (id == "vfxgraph") return make_vfx_graph_panel();
    if (id == "shadergraph") return make_shadergraph_panel();
    if (id == "build") return make_build_panel();
    if (id == "packages") return make_packages_panel();
    if (id == "road_profile") return road_window::make_profile();
    if (id == "roads") return road_window::make_panel();
    if (id == "world_audit") return make_world_audit_panel();
    if (id == "annotations") return make_annotations_panel();
    if (id == "slicer") return make_sprite_slicer_panel();
    if (id == "tile_palette") return make_tile_palette_panel();
    if (id == "localisation") return make_localisation_panel();
    if (id == "terrain") return make_terrain_panel();
    if (id == "paint") return make_paint_panel();
    if (id == "preferences") return make_preferences_panel();
    if (auto p = make_animation_panel(id)) return p;
    if (id == "palette" || id == "picker") return make_overlay_panel(id);
    if (id == "files") return make_files_panel();
    if (id == "about") return make_about_panel();
    if (auto p = make_registered_panel(id)) return p;
    return make_core_panel(id);
}

JAGE_EDITOR_MOUSE_ACTION("camera.look", "Look Around", "View", "Right Mouse", "turns the camera where it stands; W A S D Q E fly while the button is held");
JAGE_EDITOR_MOUSE_ACTION("camera.orbit", "Orbit", "View", "Alt+Left Mouse", "turns the camera around its pivot");
JAGE_EDITOR_MOUSE_ACTION("camera.pan", "Pan", "View", "Middle Mouse", "moves the camera and its pivot across the view");
JAGE_EDITOR_MOUSE_ACTION("camera.zoom", "Zoom", "View", "", "moves the camera to its pivot or away from it; the wheel does so without a button");
JAGE_EDITOR_KEY_MODE("viewport/terrain", "Scene, Terrain tool");
JAGE_EDITOR_KEY_MODE("viewport/spline", "Scene, Spline tool");

bool stroke_held(Session& s) {
    const TerrainEditing* t = scene_view(s).terrain_editing();
    const ObjectBrush* brush = find_object_brush(s);
    const TilePalette* tiles = find_tile_palette(s);
    return view_tools(s).pressed() || (t != nullptr && (t->dragging() || terrain_brush(s).outline.pressed || terrain_brush(s).copy.handle != GizmoHandle::None)) || spline_tool_dragging(s) || scene_tools(s).stroking() || (brush != nullptr && brush->stroking()) || (tiles != nullptr && tiles->dragging());
}

}  // namespace jage::editor
