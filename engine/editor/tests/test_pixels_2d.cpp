// Pixel grid, cell grid, 2D pixel/cell/neighbour snapping, arrow nudging, Rect px/m sizes, zoom list and Game Pixels.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "scene_2d_overlay.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

std::vector<std::uint8_t> solid_png(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    a::Image img;
    img.width = w;
    img.height = h;
    img.pixels.resize(std::size_t{w} * h * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = b;
        img.pixels[i + 3] = 255;
    }
    return a::encode_png(img);
}

bool make_sprite_asset(ed::Session& s, const std::string& root, const std::string& rel, std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b, double ppu, std::string& out_id) {
    if (!p::create_directories(p::join(root, "assets/sprites"))) return false;
    if (!p::write_file(p::join(root, "assets/" + rel), solid_png(w, h, r, g, b))) return false;
    if (!s.run("asset.scan").ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("sprite_mode")}, {"value", j::Value("single")}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(ppu)}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("filter_mode")}, {"value", j::Value("point")}})).ok) return false;
    if (!s.run("asset.scan").ok) return false;
    const a::AssetId sid = a::find_sprite(*s.assets(), rel);
    out_id = sid.str();
    return sid.valid();
}

void entity_world_xy(const sc::Document& doc, sc::LocalId id, double out[2]) {
    double wx = 0.0, wy = 0.0;
    for (sc::LocalId cur = id; cur.valid(); ) {
        const sc::Entity* e = doc.find(cur);
        if (e == nullptr) break;
        if (const auto it = e->components.find("Transform"); it != e->components.end()) {
            if (const j::Value* pos = it->second.find("position"); pos != nullptr && pos->type() == j::Type::Array && pos->as_array().size() >= 2) {
                wx += pos->as_array()[0].as_double();
                wy += pos->as_array()[1].as_double();
            }
        }
        cur = e->parent;
    }
    out[0] = wx;
    out[1] = wy;
}

bool on_whole_pixel(double v, double ppu) {
    const double scaled = v * ppu;
    return std::fabs(scaled - std::round(scaled)) < 1e-4;
}

}  // namespace

// Pixel snapping at 16, 32 and 100 PPU (also under a moved parent), cell snapping, arrow nudging, grids, Rect px/m and zoom steps.
JAGE_TEST(pixels_2d, pixel_and_cell_snapping_at_16_32_100_ppu_under_moved_parent_and_nudging) {
    const jage::test::TempDir dir("editor-2d-pixels", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Pixels2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("level")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);

    // Create a Camera2D and a moved parent + child sprite.
    const ed::CommandResult cam_r = s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}}));
    JAGE_CHECK(cam_r.ok);
    const std::string cam_id = cam_r.value.find("created")->as_string();

    const ed::CommandResult parent_r = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("MovedParent")},
        {"position", j::Value(j::Array{j::Value(0.37), j::Value(-1.13), j::Value(0.0)})}}));
    JAGE_CHECK(parent_r.ok);
    const std::string parent_id = parent_r.value.find("created")->as_string();

    const ed::CommandResult root_sp_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("RootSprite")},
        {"position", j::Value(j::Array{j::Value(0.11), j::Value(-0.22), j::Value(0.0)})}}));
    JAGE_CHECK(root_sp_r.ok);
    const sc::LocalId root_sp = sc::LocalId::parse(root_sp_r.value.find("created")->as_string());

    const ed::CommandResult child_sp_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("ChildSprite")},
        {"parent", j::Value(parent_id)}, {"position", j::Value(j::Array{j::Value(0.14), j::Value(0.29), j::Value(0.0)})}}));
    JAGE_CHECK(child_sp_r.ok);
    const sc::LocalId child_sp = sc::LocalId::parse(child_sp_r.value.find("created")->as_string());

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);
    JAGE_CHECK(s.run("view.snap", obj({{"pixel", j::Value(true)}, {"cell", j::Value(false)}, {"neighbour", j::Value(false)}})).ok);

    // Drag both the root sprite and the child under the moved parent at 16, 32 and 100 PPU.
    for (const double ppu : {16.0, 32.0, 100.0}) {
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(ppu)}})).ok);
        JAGE_CHECK(std::fabs(static_cast<double>(ed::scene_2d_camera_info(s).ppu) - ppu) < 1e-4);
        for (const sc::LocalId sid : {root_sp, child_sp}) {
            JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(sid.str())})}})).ok);
            const ed::CommandResult drag = s.run("gizmo.drag", obj({
                {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
                {"x", j::Value(437.3)}, {"y", j::Value(271.7)},
                {"handle", j::Value("move-xy")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
            }));
            JAGE_CHECK(drag.ok);
            double wxy[2] = {0.0, 0.0};
            entity_world_xy(*s.active()->doc, sid, wxy);
            if (!on_whole_pixel(wxy[0], ppu) || !on_whole_pixel(wxy[1], ppu))
                std::printf("    ppu=%.0f id=%s world=(%.6f, %.6f)\n", ppu, sid.str().c_str(), wxy[0], wxy[1]);
            JAGE_CHECK(on_whole_pixel(wxy[0], ppu) && on_whole_pixel(wxy[1], ppu));
        }
    }

    // Pixel grid draws at >= 8 screen points/px and stays hidden below 8 screen points/px.
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(16.0)}})).ok);
    const jage::ui::Rect view_rect{0.0f, 0.0f, 800.0f, 600.0f};
    JAGE_CHECK(s.run("selection.clear").ok);
    JAGE_CHECK(s.run("view.overlays", obj({{"kind", j::Value("camera_2d")}, {"on", j::Value(false)}})).ok);
    // At ortho_size = 600 / (2 * 7 * 16) = 2.6786 -> 7 pt/px -> no pixel grid.
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(600.0 / (2.0 * 7.0 * 16.0))}})).ok);
    jage::ui::DrawList dl_far;
    ed::paint_scene_2d_overlay(s, dl_far, view_rect);
    JAGE_CHECK(dl_far.draw_count() == 0);
    // At ortho_size = 600 / (2 * 10 * 16) = 1.875 -> 10 pt/px >= 8 -> pixel grid draws.
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(600.0 / (2.0 * 10.0 * 16.0))}})).ok);
    jage::ui::DrawList dl_near;
    ed::paint_scene_2d_overlay(s, dl_near, view_rect);
    JAGE_CHECK(dl_near.draw_count() > 0);
    JAGE_CHECK(s.run("view.overlays", obj({{"kind", j::Value("camera_2d")}, {"on", j::Value(true)}})).ok);

    // Cell grid of the chosen TileLayer2D + cell snapping + Arrow (1 px) / Shift+Arrow (1 cell) nudging.
    const ed::CommandResult tl_r = s.run("object.create", obj({{"kind", j::Value("tile-layer")}, {"name", j::Value("GroundTiles")}}));
    JAGE_CHECK(tl_r.ok);
    const std::string tl_id = tl_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("origin")}, {"value", j::Value(j::Array{j::Value(0.25), j::Value(-0.5)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("cell_size")}, {"value", j::Value(0.5)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(tl_id)})}})).ok);
    // Zoom out so pixel grid is off (< 8 pt/px) while cell grid is on (>= 6 pt/cell).
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(6.0)}})).ok);
    jage::ui::DrawList dl_cells;
    ed::paint_scene_2d_overlay(s, dl_cells, view_rect);
    JAGE_CHECK(dl_cells.draw_count() > 0);

    const ed::Camera saved = s.camera;
    s.camera.x = 1.0e10f;
    s.camera.y = -1.0e10f;
    s.camera.ortho_size = 1;
    jage::ui::DrawList distant;
    ed::paint_scene_2d_overlay(s, distant, view_rect);
    JAGE_CHECK(distant.draw_count() == 0);
    s.camera = saved;

    // Cell snap drag puts sprite on origin + k * cell_size.
    JAGE_CHECK(s.run("view.snap", obj({{"pixel", j::Value(false)}, {"cell", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(root_sp.str())})}})).ok);
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(421.0)}, {"y", j::Value(277.0)},
        {"handle", j::Value("move-xy")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double cxy[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, root_sp, cxy);
    JAGE_CHECK(std::fabs(((cxy[0] - 0.25) / 0.5) - std::round((cxy[0] - 0.25) / 0.5)) < 1e-4);
    JAGE_CHECK(std::fabs(((cxy[1] + 0.5) / 0.5) - std::round((cxy[1] + 0.5) / 0.5)) < 1e-4);

    // Arrow key nudges by 1 artwork pixel (1/16 m); Shift+Arrow nudges by 1 tile cell (0.5 m).
    JAGE_CHECK(app.frame(0.016f));
    const auto send_key = [&](p::Key key, bool shift) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = key;
        e.mods.shift = shift;
        app.handle_event(e);
    };
    double before_nudge[2] = {0.0, 0.0}, after_px[2] = {0.0, 0.0}, after_cell[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, root_sp, before_nudge);
    send_key(p::Key::Right, false);
    entity_world_xy(*s.active()->doc, root_sp, after_px);
    JAGE_CHECK(std::fabs((after_px[0] - before_nudge[0]) - (1.0 / 16.0)) < 1e-5);
    send_key(p::Key::Up, true);
    entity_world_xy(*s.active()->doc, root_sp, after_cell);
    JAGE_CHECK(std::fabs((after_cell[1] - after_px[1]) - 0.5) < 1e-5);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
    double undone[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, root_sp, undone);
    JAGE_CHECK(std::fabs(undone[0] - before_nudge[0]) < 1e-5 && std::fabs(undone[1] - before_nudge[1]) < 1e-5);

    // Rect tool pixel/metre sizes and 2D zoom 1:1 / integer multiples.
    JAGE_CHECK(s.run("tool.rect").ok && app.frame(0.016f));
    JAGE_CHECK(ed::set_entity_rect_size_2d(s, root_sp, 0, 2.0f, error));
    float sz_m[2] = {0.0f, 0.0f}, sz_px[2] = {0.0f, 0.0f};
    JAGE_CHECK(ed::entity_rect_size_2d(s, root_sp, sz_m, sz_px));
    JAGE_CHECK(std::fabs(sz_m[0] - 2.0f) < 1e-3f && std::fabs(sz_px[0] - 32.0f) < 1e-2f);
    const float ortho_1x = ed::scene_2d_ortho_for_zoom(s, 600.0f, 1.0f, 1.0f);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(static_cast<double>(ortho_1x))}})).ok);
    JAGE_CHECK(std::fabs(ed::scene_2d_zoom_ratio(s, 800.0f, 600.0f, 1.0f) - 1.0f) < 1e-3f);
    const float ortho_4x = ed::scene_2d_ortho_for_zoom(s, 600.0f, 1.0f, 4.0f);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(static_cast<double>(ortho_4x))}})).ok);
    JAGE_CHECK(std::fabs(ed::scene_2d_zoom_ratio(s, 800.0f, 600.0f, 1.0f) - 4.0f) < 1e-3f);

    // Finding 7: rect.size command sets local width on a 90-degree rotated sprite and toolbar fields stay synced.
    const double s45 = std::sqrt(0.5);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(root_sp.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")},
        {"value", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(s45), j::Value(s45)})}})).ok);
    const ed::CommandResult rs_r = s.run("rect.size", obj({{"id", j::Value(root_sp.str())}, {"width", j::Value(48.0)}, {"unit", j::Value("px")}}));
    JAGE_CHECK(rs_r.ok);
    if (rs_r.ok) {
        JAGE_CHECK(std::fabs(rs_r.value.find("width_px")->as_double() - 48.0) < 1e-3);
        JAGE_CHECK(std::fabs(rs_r.value.find("width_m")->as_double() - 3.0) < 1e-3);
        JAGE_CHECK(std::fabs(rs_r.value.find("height_m")->as_double() - 1.0) < 1e-3);
    }
    JAGE_CHECK(app.frame(0.016f));
    const jage::ui::Element* wpx_field = app.main_window().doc->root().find("rect-size-w-px");
    JAGE_CHECK(wpx_field != nullptr && wpx_field->text() == "48px");
    // Changing via command again refreshes the toolbar field on the next frame without rebuilding the bar.
    JAGE_CHECK(s.run("rect.size", obj({{"id", j::Value(root_sp.str())}, {"width", j::Value(32.0)}, {"unit", j::Value("px")}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    wpx_field = app.main_window().doc->root().find("rect-size-w-px");
    JAGE_CHECK(wpx_field != nullptr && wpx_field->text() == "32px");

    // Finding 9: object.create in 2D respects Px without cm rounding (1/32 m = 0.03125 m stays exact).
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(32.0)}})).ok);
    JAGE_CHECK(s.run("view.snap", obj({{"pixel", j::Value(true)}, {"cell", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.033)}, {"y", j::Value(0.064)}})).ok);
    const ed::CommandResult cr32 = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("PxSnapObj")}}));
    JAGE_CHECK(cr32.ok);
    if (cr32.ok) {
        const sc::LocalId id32 = sc::LocalId::parse(cr32.value.find("created")->as_string());
        double p32[2] = {0.0, 0.0};
        entity_world_xy(*s.active()->doc, id32, p32);
        JAGE_CHECK(std::fabs(p32[0] - (1.0 / 32.0)) < 1e-6 && std::fabs(p32[1] - (2.0 / 32.0)) < 1e-6);
    }
    s.shutdown();
}

// Two tiles of different sizes meet with a gap of 0 after a drag with neighbour snapping, with guide lines naming what was met.
JAGE_TEST(pixels_2d, neighbour_snap_joins_different_size_tiles_with_zero_gap_and_names_guide) {
    const jage::test::TempDir dir("editor-2d-neighbour", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Neighbour2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("snap")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);

    std::string big_sprite, small_sprite;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/big_tile.png", 48, 32, 80, 150, 220, 16.0, big_sprite));    // 3.0 x 2.0 m
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/small_tile.png", 16, 16, 220, 120, 60, 16.0, small_sprite));  // 1.0 x 1.0 m

    const ed::CommandResult b_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("BigTile")},
        {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(b_r.ok);
    const sc::LocalId big_id = sc::LocalId::parse(b_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(big_id.str())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(big_sprite)}})).ok);

    const ed::CommandResult a_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("SmallTile")},
        {"position", j::Value(j::Array{j::Value(2.8), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(a_r.ok);
    const sc::LocalId small_id = sc::LocalId::parse(a_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(small_id.str())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(small_sprite)}})).ok);

    // BigTile spans x = [-1.5, +1.5], y = [-1.0, +1.0]. SmallTile spans width 1.0, height 1.0.
    // Drag SmallTile from x = 2.8 toward x = 2.04 (left edge 1.54, within 10 points of BigTile right edge 1.5).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(1.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("tool.rect").ok);
    JAGE_CHECK(s.run("view.snap", obj({{"neighbour", j::Value(true)}, {"pixel", j::Value(false)}, {"cell", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(small_id.str())})}})).ok);

    const float view_w = 800.0f, view_h = 600.0f;
    const float world_per_pt = (2.0f * s.camera.ortho_size) / view_h;
    const float drag_dx_pts = (-0.76f) / world_per_pt;  // raw x = 2.8 - 0.76 = 2.04 -> left edge 1.54 vs BigTile right edge 1.50
    const ed::CommandResult drag = s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(static_cast<double>(400.0f + drag_dx_pts))}, {"y", j::Value(300.0)},
        {"handle", j::Value("rect-move")}, {"width", j::Value(static_cast<double>(view_w))}, {"height", j::Value(static_cast<double>(view_h))},
    }));
    JAGE_CHECK(drag.ok);

    double blo[2], bhi[2], bpiv[2], slo[2], shi[2], spiv[2];
    JAGE_CHECK(ed::sprite_world_bounds_2d(s, *s.active()->doc, big_id, blo, bhi, bpiv));
    JAGE_CHECK(ed::sprite_world_bounds_2d(s, *s.active()->doc, small_id, slo, shi, spiv));
    const double gap = std::fabs(slo[0] - bhi[0]);
    std::printf("    neighbour snap gap=%.9f m (SmallTile left=%.6f, BigTile right=%.6f)\n", gap, slo[0], bhi[0]);
    JAGE_CHECK(gap < 1e-6);

    // Guide line names BigTile and right edge.
    const j::Value* guides = drag.value.find("guides");
    JAGE_CHECK(guides != nullptr && guides->type() == j::Type::Array && !guides->as_array().empty());
    bool named_right = false;
    if (guides != nullptr && guides->type() == j::Type::Array) {
        for (const j::Value& g : guides->as_array()) {
            const j::Value* lbl = g.find("label");
            if (lbl != nullptr && lbl->type() == j::Type::String && lbl->as_string() == "BigTile: right edge") named_right = true;
        }
    }
    JAGE_CHECK(named_right);
    JAGE_CHECK(!ed::scene_2d_snap_guides(s).empty());

    // Finding 8: pulling a Rect side also snaps to a neighbour sprite edge with a guide line.
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(small_id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")},
        {"value", j::Value(j::Array{j::Value(2.5), j::Value(0.0), j::Value(0.0)})}})).ok);
    // SmallTile now spans [2.0, 3.0]; drag its left edge toward BigTile's right edge at 1.5 (raw target 1.54 -> snaps to 1.50).
    const ed::CommandResult side_drag = s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(static_cast<double>(400.0f - 0.46f / world_per_pt))}, {"y", j::Value(300.0)},
        {"handle", j::Value("rect-left")}, {"width", j::Value(static_cast<double>(view_w))}, {"height", j::Value(static_cast<double>(view_h))},
    }));
    JAGE_CHECK(side_drag.ok);
    JAGE_CHECK(ed::sprite_world_bounds_2d(s, *s.active()->doc, small_id, slo, shi, spiv));
    JAGE_CHECK(std::fabs(slo[0] - bhi[0]) < 1e-4);
    const j::Value* side_guides = side_drag.value.find("guides");
    JAGE_CHECK(side_guides != nullptr && side_guides->type() == j::Type::Array && !side_guides->as_array().empty());
    s.shutdown();
}

// With Game Pixels on, the camera's frame in Scene view matches the Game tab pixel for pixel, including Parallax2D layers.
JAGE_TEST(pixels_2d, game_pixels_matches_game_tab_pixel_for_pixel_with_parallax) {
    if (!jage::test::require_native_backend("Game Pixels reference comparison")) return;
    const jage::test::TempDir dir("editor-2d-game-pixels", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "GamePixels2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("project.set", obj({{"field", j::Value("default_width")}, {"value", j::Value(640)}})).ok);
    JAGE_CHECK(s.run("project.set", obj({{"field", j::Value("default_height")}, {"value", j::Value(360)}})).ok);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("gp")}, {"camera_and_light", j::Value(false)}})).ok);

    std::string fg_sprite, bg_sprite;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/fg.png", 16, 16, 220, 70, 50, 16.0, fg_sprite));
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/bg.png", 32, 16, 40, 180, 120, 16.0, bg_sprite));

    // Camera2D at a non-zero world position so Parallax2D visibly offsets the background sprite.
    const ed::CommandResult cam_r = s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("MainCam2D")},
        {"position", j::Value(j::Array{j::Value(1.25), j::Value(-0.5), j::Value(5.0)})}}));
    JAGE_CHECK(cam_r.ok);
    const std::string cam_id = cam_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_width")}, {"value", j::Value(160)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_height")}, {"value", j::Value(90)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(16.0)}})).ok);

    const ed::CommandResult fg_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Fg")},
        {"position", j::Value(j::Array{j::Value(1.0), j::Value(-0.5), j::Value(0.0)})}}));
    JAGE_CHECK(fg_r.ok);
    const std::string fg_id = fg_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(fg_id)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(fg_sprite)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(fg_id)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("order_in_layer")}, {"value", j::Value(2)}})).ok);

    const ed::CommandResult plx_r = s.run("object.create", obj({{"kind", j::Value("parallax-layer")}, {"name", j::Value("FarLayer")},
        {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(plx_r.ok);
    const std::string plx_id = plx_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(plx_id)}, {"type", j::Value("Parallax2D")}, {"field", j::Value("factor")}, {"value", j::Value(j::Array{j::Value(0.5), j::Value(0.5)})}})).ok);

    const ed::CommandResult bg_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Bg")},
        {"parent", j::Value(plx_id)}, {"position", j::Value(j::Array{j::Value(0.5), j::Value(-0.25), j::Value(-1.0)})}}));
    JAGE_CHECK(bg_r.ok);
    const std::string bg_id = bg_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(bg_id)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(bg_sprite)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(bg_id)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("order_in_layer")}, {"value", j::Value(0)}})).ok);
    JAGE_CHECK(s.run("selection.clear").ok);

    // Render Game tab at 640x360 (160x90 enlarged by 4).
    const ed::CommandResult gr = s.run("game.render", obj({{"width", j::Value(640)}, {"height", j::Value(360)}, {"out", j::Value("game.png")}}));
    if (!gr.ok) std::printf("    game.render failed: %s\n", gr.error.c_str());
    JAGE_CHECK(gr.ok);

    // Render Scene view with Game Pixels ON at 720x400 (larger than the 640x360 camera frame).
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.game_pixels", obj({{"on", j::Value(true)}, {"preset", j::Value("Project")}})).ok);
    const ed::CommandResult sr = s.run("viewport.render", obj({{"width", j::Value(720)}, {"height", j::Value(400)}, {"out", j::Value("scene_gp.png")}}));
    if (!sr.ok) std::printf("    viewport.render failed: %s\n", sr.error.c_str());
    JAGE_CHECK(sr.ok);

    // Decode both PNGs and compare every pixel inside the 640x360 camera frame centered at (40, 20).
    std::vector<std::uint8_t> g_bytes, s_bytes;
    a::Image g_img, s_img;
    JAGE_CHECK(p::read_file(p::join(root, "game.png"), g_bytes) && a::decode_image_rgba8(g_bytes, g_img, error));
    JAGE_CHECK(p::read_file(p::join(root, "scene_gp.png"), s_bytes) && a::decode_image_rgba8(s_bytes, s_img, error));
    JAGE_CHECK(g_img.width == 640 && g_img.height == 360 && s_img.width == 720 && s_img.height == 400);

    std::size_t diff_pixels = 0;
    std::size_t fg_pixels = 0, bg_pixels = 0;
    if (g_img.width == 640 && g_img.height == 360 && s_img.width == 720 && s_img.height == 400) {
        const std::uint32_t ox = (s_img.width - g_img.width) / 2;
        const std::uint32_t oy = (s_img.height - g_img.height) / 2;
        for (std::uint32_t y = 0; y < g_img.height; ++y) {
            for (std::uint32_t x = 0; x < g_img.width; ++x) {
                const std::size_t gi = (std::size_t{y} * g_img.width + x) * 4;
                const std::size_t si = (std::size_t{y + oy} * s_img.width + (x + ox)) * 4;
                if (g_img.pixels[gi] > 180 && g_img.pixels[gi + 1] < 100) ++fg_pixels;
                if (g_img.pixels[gi + 1] > 140 && g_img.pixels[gi] < 80) ++bg_pixels;
                if (g_img.pixels[gi] != s_img.pixels[si] || g_img.pixels[gi + 1] != s_img.pixels[si + 1] || g_img.pixels[gi + 2] != s_img.pixels[si + 2])
                    ++diff_pixels;
            }
        }
    }
    std::printf("    game_pixels comparison: diff=%zu / 230400 (fg=%zu bg=%zu)\n", diff_pixels, fg_pixels, bg_pixels);
    JAGE_CHECK(fg_pixels > 500 && bg_pixels > 500);
    JAGE_CHECK(diff_pixels == 0);

    // Pan Scene view AWAY from the 2D camera by (+1.0, +0.5) world units (+16, +8 artwork px = +64, +32 screen px at 4x scale).
    // Parallax2D must still evaluate at the 2D camera's position, so the overlapping region stays pixel-identical to GameView!
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(2.25)}, {"y", j::Value(0.0)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(720)}, {"height", j::Value(400)}, {"out", j::Value("scene_gp_panned.png")}})).ok);
    std::vector<std::uint8_t> pan_bytes;
    a::Image pan_img;
    JAGE_CHECK(p::read_file(p::join(root, "scene_gp_panned.png"), pan_bytes) && a::decode_image_rgba8(pan_bytes, pan_img, error));
    std::size_t pan_diff = 0, pan_bg = 0;
    // View moved right by +64 px and up by +32 px, so world pixels shift left by 64 and down by 32 in screen coords.
    for (std::uint32_t y = 0; y < g_img.height; ++y) {
        for (std::uint32_t x = 0; x < g_img.width; ++x) {
            const int sx = static_cast<int>(x) + static_cast<int>((s_img.width - g_img.width) / 2) - 64;
            const int sy = static_cast<int>(y) + static_cast<int>((s_img.height - g_img.height) / 2) + 32;
            if (sx < 0 || sy < 0 || sx >= static_cast<int>(pan_img.width) || sy >= static_cast<int>(pan_img.height)) continue;
            const std::size_t gi = (std::size_t{y} * g_img.width + x) * 4;
            const std::size_t pi = (std::size_t{static_cast<std::uint32_t>(sy)} * pan_img.width + static_cast<std::uint32_t>(sx)) * 4;
            if (g_img.pixels[gi + 1] > 140 && g_img.pixels[gi] < 80) ++pan_bg;
            if (g_img.pixels[gi] != pan_img.pixels[pi] || g_img.pixels[gi + 1] != pan_img.pixels[pi + 1] || g_img.pixels[gi + 2] != pan_img.pixels[pi + 2])
                ++pan_diff;
        }
    }
    std::printf("    game_pixels panned (+1.0, +0.5 m) comparison: diff=%zu (bg_overlap=%zu)\n", pan_diff, pan_bg);
    JAGE_CHECK(pan_bg > 500 && pan_diff == 0);

    // With Game Pixels OFF at the same panned view, Parallax2D uses the Scene view's panned eye, shifting Bg relative to Fg.
    JAGE_CHECK(s.run("view.game_pixels", obj({{"on", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(2.25)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(400.0 / (2.0 * 4.0 * 16.0))}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(720)}, {"height", j::Value(400)}, {"out", j::Value("scene_off.png")}})).ok);
    std::vector<std::uint8_t> off_bytes;
    a::Image off_img;
    JAGE_CHECK(p::read_file(p::join(root, "scene_off.png"), off_bytes) && a::decode_image_rgba8(off_bytes, off_img, error));
    const auto bg_min_x = [](const a::Image& im) {
        int mx = 9999;
        for (std::uint32_t y = 0; y < im.height; ++y)
            for (std::uint32_t x = 0; x < im.width; ++x) {
                const std::size_t i = (std::size_t{y} * im.width + x) * 4;
                if (im.pixels[i + 1] > 140 && im.pixels[i] < 80) mx = std::min(mx, static_cast<int>(x));
            }
        return mx;
    };
    const int bg_gp = bg_min_x(pan_img), bg_off = bg_min_x(off_img);
    std::printf("    panned bg left x: Game Pixels ON=%d, OFF=%d (shift=%d px)\n", bg_gp, bg_off, bg_off - bg_gp);
    JAGE_CHECK(bg_gp < 9999 && bg_off < 9999 && std::abs(bg_off - bg_gp) >= 20);
    s.shutdown();
}

// CLI and MCP twins for view.snap (pixel, cell, neighbour) and view.game_pixels.
JAGE_TEST(pixels_2d, view_snap_and_game_pixels_cli_and_mcp_twins) {
    const jage::test::TempDir dir("editor-2d-cli-mcp", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Twins2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);

    ed::McpServer mcp(s);
    const std::string snap_mcp = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"view.snap","arguments":{"pixel":true,"cell":true,"neighbour":true}}})");
    JAGE_CHECK(snap_mcp.find("\"isError\":true") == std::string::npos && s.snap.pixel && s.snap.cell && s.snap.neighbour);

    // Finding 12: turning Game Pixels on in a scene without a Camera2D fails with an actionable error.
    const std::string gp_nocam = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"view.game_pixels","arguments":{"on":true,"preset":"1280x720"}}})");
    JAGE_CHECK(gp_nocam.find("\"isError\":true") != std::string::npos && gp_nocam.find("no 2D camera") != std::string::npos && !s.view_game_pixels);

    // Add a Camera2D and a Sprite so Game Pixels and rect.size work over both MCP and CLI.
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}})).ok);
    const ed::CommandResult sp_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Hero")}}));
    JAGE_CHECK(sp_r.ok);
    const std::string hero_id = sp_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("scene.save").ok);

    const std::string gp_mcp = mcp.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"view.game_pixels","arguments":{"on":true,"preset":"1280x720"}}})");
    JAGE_CHECK(gp_mcp.find("\"isError\":true") == std::string::npos && s.view_game_pixels && s.view_game_pixels_preset == "1280x720");
    JAGE_CHECK(!s.run("view.game_pixels", obj({{"zoom", j::Value(1.0e100)}})).ok && s.view_game_pixels_zoom == 0);

    const std::string gp_bad = mcp.handle(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"view.game_pixels","arguments":{"preset":"NoSuchPreset"}}})");
    JAGE_CHECK(gp_bad.find("\"isError\":true") != std::string::npos);

    const std::string rs_mcp = mcp.handle(std::string(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"rect.size","arguments":{"id":")") + hero_id + R"(","width":32,"height":16,"unit":"px"}}})");
    JAGE_CHECK(rs_mcp.find("\"isError\":true") == std::string::npos && rs_mcp.find("width_m") != std::string::npos);
    float hm[2] = {0.0f, 0.0f}, hpx[2] = {0.0f, 0.0f};
    JAGE_CHECK(ed::entity_rect_size_2d(s, sc::LocalId::parse(hero_id), hm, hpx) && std::fabs(hpx[0] - 32.0f) < 1e-2f && std::fabs(hpx[1] - 16.0f) < 1e-2f);

    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "view.snap", "--project", root, "--scene", "main", "pixel=true", "cell=true", "neighbour=true"}, res, 0));
    JAGE_CHECK(res.stdout_text.find("\"pixel\": true") != std::string::npos && res.stdout_text.find("\"cell\": true") != std::string::npos && res.stdout_text.find("\"neighbour\": true") != std::string::npos);

    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "view.game_pixels", "--project", root, "--scene", "main", "on=true", "preset=1280x720"}, res, 0));
    JAGE_CHECK(res.stdout_text.find("\"on\": true") != std::string::npos && res.stdout_text.find("\"preset\": \"1280x720\"") != std::string::npos);

    const std::string id_arg = "id=" + hero_id;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "rect.size", "--project", root, "--scene", "main", id_arg, "width=48", "unit=px"}, res, 0));
    JAGE_CHECK(res.stdout_text.find("\"width_px\": 48") != std::string::npos);
    s.shutdown();
}

// Finding 1: leaving 2D while Game Pixels is on restores the 3D view, 3D orbit and 3D grid.
JAGE_TEST(pixels_2d, leaving_2d_disables_game_pixels_and_restores_3d_view) {
    if (!jage::test::require_native_backend("Game Pixels 3D restore")) return;
    const jage::test::TempDir dir("editor-2d-gp-3d", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "GP3D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("s")}, {"camera_and_light", j::Value(false)}})).ok);

    std::string sp_id;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/box.png", 16, 16, 220, 60, 40, 16.0, sp_id));
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}})).ok);
    const ed::CommandResult sr = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Box")}}));
    JAGE_CHECK(sr.ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(sr.value.find("created")->as_string())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(sp_id)}})).ok);
    JAGE_CHECK(s.run("selection.clear").ok);

    // Reference 3D view.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.25)}, {"orthographic", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}, {"out", j::Value("ref3d.png")}})).ok);

    // Enter 2D, enable Game Pixels, then leave 2D without turning Game Pixels off.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.game_pixels", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(false)}})).ok);
    JAGE_CHECK(!s.camera.mode_2d && !s.camera.orthographic);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}, {"out", j::Value("back3d.png")}})).ok);

    // Orbiting in 3D must change the rendered picture.
    JAGE_CHECK(s.run("view.orbit", obj({{"yaw", j::Value(0.6)}, {"pitch", j::Value(-0.15)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}, {"out", j::Value("orbit3d.png")}})).ok);

    std::vector<std::uint8_t> b_ref, b_back, b_orbit;
    a::Image i_ref, i_back, i_orbit;
    JAGE_CHECK(p::read_file(p::join(root, "ref3d.png"), b_ref) && a::decode_image_rgba8(b_ref, i_ref, error));
    JAGE_CHECK(p::read_file(p::join(root, "back3d.png"), b_back) && a::decode_image_rgba8(b_back, i_back, error));
    JAGE_CHECK(p::read_file(p::join(root, "orbit3d.png"), b_orbit) && a::decode_image_rgba8(b_orbit, i_orbit, error));
    JAGE_CHECK(i_ref.pixels == i_back.pixels);
    JAGE_CHECK(i_back.pixels != i_orbit.pixels);
    s.shutdown();
}

// Finding 2: in Game Pixels, rendered picture, handles and wheel zoom share one single camera.
JAGE_TEST(pixels_2d, game_pixels_picture_handles_and_wheel_share_one_camera) {
    if (!jage::test::require_native_backend("Game Pixels single camera")) return;
    const jage::test::TempDir dir("editor-2d-gp-onecam", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "GPOneCam", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    JAGE_CHECK(s.run("project.set", obj({{"field", j::Value("default_width")}, {"value", j::Value(640)}})).ok);
    JAGE_CHECK(s.run("project.set", obj({{"field", j::Value("default_height")}, {"value", j::Value(360)}})).ok);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("s")}, {"camera_and_light", j::Value(false)}})).ok);

    std::string sp_id;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/tile.png", 16, 16, 230, 50, 40, 16.0, sp_id));
    const ed::CommandResult cam_r = s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}}));
    JAGE_CHECK(cam_r.ok);
    const std::string cam_id = cam_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_width")}, {"value", j::Value(160)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_height")}, {"value", j::Value(90)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id)}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(16.0)}})).ok);

    const ed::CommandResult sp_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Red")}}));
    JAGE_CHECK(sp_r.ok);
    const std::string red_id = sp_r.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(red_id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(-2.0), j::Value(1.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(red_id)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(sp_id)}})).ok);

    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.game_pixels", obj({{"on", j::Value(true)}, {"preset", j::Value("Project")}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(red_id)})}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);

    // Render at a DIFFERENT size (900x540) than the view had when view.game_pixels was toggled!
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(900)}, {"height", j::Value(540)}, {"out", j::Value("gp_resized.png")}})).ok);
    std::vector<std::uint8_t> bytes;
    a::Image img;
    JAGE_CHECK(p::read_file(p::join(root, "gp_resized.png"), bytes) && a::decode_image_rgba8(bytes, img, error));

    // Find the centroid and width of the red sprite in the rendered image.
    int min_x = 9999, max_x = -1, min_y = 9999, max_y = -1;
    for (std::uint32_t y = 0; y < img.height; ++y) {
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const std::size_t idx = (std::size_t{y} * img.width + x) * 4;
            if (img.pixels[idx] > 180 && img.pixels[idx + 1] < 90) {
                min_x = std::min(min_x, static_cast<int>(x)); max_x = std::max(max_x, static_cast<int>(x));
                min_y = std::min(min_y, static_cast<int>(y)); max_y = std::max(max_y, static_cast<int>(y));
            }
        }
    }
    JAGE_CHECK(max_x > min_x && max_y > min_y);
    const double rendered_cx = 0.5 * (min_x + max_x + 1);
    const double rendered_cy = 0.5 * (min_y + max_y + 1);
    const int rendered_w = max_x - min_x + 1;

    // Ask gizmo.pick for the gizmo origin at 900x540: MUST match rendered sprite center within 1 px!
    const ed::CommandResult pk = s.run("gizmo.pick", obj({{"x", j::Value(rendered_cx)}, {"y", j::Value(rendered_cy)}, {"width", j::Value(900.0)}, {"height", j::Value(540.0)}}));
    JAGE_CHECK(pk.ok);
    const j::Value* orig = pk.value.find("origin");
    JAGE_CHECK(orig != nullptr && orig->type() == j::Type::Array && orig->as_array().size() == 2);
    if (orig != nullptr && orig->as_array().size() == 2) {
        const double gx = orig->as_array()[0].as_double(), gy = orig->as_array()[1].as_double();
        std::printf("    gp resized (900x540): rendered=(%.1f, %.1f, w=%d) gizmo=(%.1f, %.1f)\n", rendered_cx, rendered_cy, rendered_w, gx, gy);
        JAGE_CHECK(std::fabs(gx - rendered_cx) <= 1.5 && std::fabs(gy - rendered_cy) <= 1.5);
    }

    // Send a wheel-up event on viewport-canvas while Game Pixels is on: rendered sprite width must grow by whole multiple (4x -> 5x: 64 -> 80 px).
    JAGE_CHECK(app.frame(0.016f));
    jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr && canvas->on_pointer);
    if (canvas != nullptr && canvas->on_pointer) {
        const jage::ui::Rect r = canvas->box().world;
        jage::ui::PointerEventRef wev{"wheel", r.x + r.width * 0.5f, r.y + r.height * 0.5f, 0, 0.0f, 1.0f};
        canvas->on_pointer(*canvas, wev);
    }
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(900)}, {"height", j::Value(540)}, {"out", j::Value("gp_wheeled.png")}})).ok);
    std::vector<std::uint8_t> wbytes;
    a::Image wimg;
    JAGE_CHECK(p::read_file(p::join(root, "gp_wheeled.png"), wbytes) && a::decode_image_rgba8(wbytes, wimg, error));
    int wmin_x = 9999, wmax_x = -1;
    for (std::uint32_t y = 0; y < wimg.height; ++y) {
        for (std::uint32_t x = 0; x < wimg.width; ++x) {
            const std::size_t idx = (std::size_t{y} * wimg.width + x) * 4;
            if (wimg.pixels[idx] > 180 && wimg.pixels[idx + 1] < 90) {
                wmin_x = std::min(wmin_x, static_cast<int>(x)); wmax_x = std::max(wmax_x, static_cast<int>(x));
            }
        }
    }
    const int wheeled_w = wmax_x - wmin_x + 1;
    std::printf("    gp wheel-up sprite width: %d -> %d px\n", rendered_w, wheeled_w);
    JAGE_CHECK(rendered_w == 64 && wheeled_w == 80);
    s.shutdown();
}

// Finding 3: Local space with Px/Cell/Edges on a turned sprite moves along the pointer/arrow, and snap=true turns snapping off.
JAGE_TEST(pixels_2d, local_space_turned_sprite_moves_along_pointer_and_arrow_with_2d_snap) {
    const jage::test::TempDir dir("editor-2d-turned", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Turned2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("s")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}})).ok);

    // 90-degree Z-rotated sprite at origin.
    const ed::CommandResult s90_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Rot90")},
        {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(s90_r.ok);
    const sc::LocalId s90 = sc::LocalId::parse(s90_r.value.find("created")->as_string());
    const double s45 = std::sqrt(0.5);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(s90.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")},
        {"value", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(s45), j::Value(s45)})}})).ok);

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("view.space", obj({{"mode", j::Value("local")}})).ok);
    JAGE_CHECK(s.run("view.snap", obj({{"pixel", j::Value(true)}, {"cell", j::Value(false)}, {"neighbour", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(s90.str())})}})).ok);

    // 1. Rect move right (+X on screen) must move world +X, NOT world +Y.
    JAGE_CHECK(s.run("tool.rect").ok);
    const double wpp = (2.0 * 4.0) / 600.0;
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 1.0 / wpp)}, {"y", j::Value(300.0)},
        {"handle", j::Value("rect-move")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double p90[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, s90, p90);
    std::printf("    rot90 rect-move +X -> (%.4f, %.4f)\n", p90[0], p90[1]);
    JAGE_CHECK(std::fabs(p90[0] - 1.0) < 0.07 && std::fabs(p90[1]) < 1e-4);

    // 2. Local move-x arrow of a 90-deg Z-rotated sprite points along world +Y: dragging up (-y in screen) must move world +Y!
    JAGE_CHECK(s.run("tool.move").ok);
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0)}, {"y", j::Value(300.0 - 1.0 / wpp)},
        {"handle", j::Value("move-x")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double p90b[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, s90, p90b);
    std::printf("    rot90 local move-x (+Y) -> (%.4f, %.4f)\n", p90b[0], p90b[1]);
    JAGE_CHECK(std::fabs(p90b[0] - p90[0]) < 1e-4 && std::fabs(p90b[1] - 1.0) < 0.07);

    // 3. 45-degree Z-rotated sprite along local move-x stays on the 45-degree line (dx == dy > 0).
    const ed::CommandResult s45_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Rot45")}}));
    JAGE_CHECK(s45_r.ok);
    const sc::LocalId id45 = sc::LocalId::parse(s45_r.value.find("created")->as_string());
    const double qz = std::sin(3.14159265358979323846 / 8.0), qw = std::cos(3.14159265358979323846 / 8.0);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id45.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")},
        {"value", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(qz), j::Value(qw)})}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id45.str())})}})).ok);
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 1.0 / wpp)}, {"y", j::Value(300.0 - 1.0 / wpp)},
        {"handle", j::Value("move-x")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double p45[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, id45, p45);
    std::printf("    rot45 local move-x -> (%.4f, %.4f)\n", p45[0], p45[1]);
    JAGE_CHECK(p45[0] > 0.5 && std::fabs(p45[0] - p45[1]) < 1e-4);

    // 4. Holding snap-invert (snap=true) while pixel snapping is on moves by the exact unsnapped amount (no 1/16 snapping).
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 0.137 / wpp)}, {"y", j::Value(300.0)},
        {"handle", j::Value("move-xy")}, {"snap", j::Value(true)}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double p45_inv[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, id45, p45_inv);
    JAGE_CHECK(std::fabs((p45_inv[0] - p45[0]) - 0.137) < 1e-3);
    s.shutdown();
}

// Finding 5: Edges does not snap a dragged parent to its own child sprite.
JAGE_TEST(pixels_2d, neighbour_snap_ignores_children_of_dragged_parent) {
    const jage::test::TempDir dir("editor-2d-parent-child", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "ParentChild2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("s")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);

    std::string sp_id;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/body.png", 16, 16, 90, 180, 90, 16.0, sp_id));
    const ed::CommandResult par_r = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Character")}}));
    JAGE_CHECK(par_r.ok);
    const sc::LocalId par = sc::LocalId::parse(par_r.value.find("created")->as_string());
    const ed::CommandResult ch_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("Body")}, {"parent", j::Value(par.str())}}));
    JAGE_CHECK(ch_r.ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(ch_r.value.find("created")->as_string())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(sp_id)}})).ok);

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);
    JAGE_CHECK(s.run("view.snap", obj({{"neighbour", j::Value(true)}, {"pixel", j::Value(false)}, {"cell", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(par.str())})}})).ok);

    // Drag parent by +0.05 m (within 10 screen points of its own child's center/pivot at 0.0).
    const double wpp = (2.0 * 4.0) / 600.0;
    const ed::CommandResult drag = s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 0.05 / wpp)}, {"y", j::Value(300.0)},
        {"handle", j::Value("move-xy")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    }));
    JAGE_CHECK(drag.ok);
    double pxy[2] = {0.0, 0.0};
    entity_world_xy(*s.active()->doc, par, pxy);
    std::printf("    dragged parent with child: x=%.5f (want 0.05)\n", pxy[0]);
    JAGE_CHECK(std::fabs(pxy[0] - 0.05) < 1e-3);
    JAGE_CHECK(drag.value.find("guides") == nullptr);
    s.shutdown();
}

// Finding 6: with Cell on, a 1-cell centred sprite fills its cell; with Px on, an odd-width sprite's pixel edges lie on the pixel grid.
JAGE_TEST(pixels_2d, cell_fills_whole_cell_and_px_aligns_artwork_pixel_edges) {
    const jage::test::TempDir dir("editor-2d-edges-grid", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "EdgesGrid2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("s")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("tile-layer")}, {"name", j::Value("Tiles")}})).ok);

    std::string cell_sp, odd_sp;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/cell16.png", 16, 16, 100, 200, 100, 16.0, cell_sp));  // 1.0 x 1.0 m (1 cell)
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/odd15.png", 15, 15, 200, 100, 100, 16.0, odd_sp));    // 15/16 m (odd pixel width)

    const ed::CommandResult c_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("OneCell")}}));
    JAGE_CHECK(c_r.ok);
    const sc::LocalId cid = sc::LocalId::parse(c_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cid.str())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(cell_sp)}})).ok);

    const ed::CommandResult o_r = s.run("object.create", obj({{"kind", j::Value("sprite")}, {"name", j::Value("OddSprite")}}));
    JAGE_CHECK(o_r.ok);
    const sc::LocalId oid = sc::LocalId::parse(o_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(oid.str())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(odd_sp)}})).ok);

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);
    const double wpp = (2.0 * 4.0) / 600.0;

    // Cell snap: OneCell dragged by (+1.3, +2.2) must land filling a whole cell [k, k+1] (edges on integers, center on k+0.5).
    JAGE_CHECK(s.run("view.snap", obj({{"cell", j::Value(true)}, {"pixel", j::Value(false)}, {"neighbour", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(cid.str())})}})).ok);
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 1.3 / wpp)}, {"y", j::Value(300.0 - 2.2 / wpp)},
        {"handle", j::Value("move-xy")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double clo[2], chi[2], cpiv[2];
    JAGE_CHECK(ed::sprite_world_bounds_2d(s, *s.active()->doc, cid, clo, chi, cpiv));
    std::printf("    cell snap 1-cell sprite bounds: [%.4f, %.4f] x [%.4f, %.4f]\n", clo[0], chi[0], clo[1], chi[1]);
    JAGE_CHECK(std::fabs(clo[0] - std::round(clo[0])) < 1e-4 && std::fabs(clo[1] - std::round(clo[1])) < 1e-4);
    JAGE_CHECK(std::fabs(chi[0] - (clo[0] + 1.0)) < 1e-4 && std::fabs(chi[1] - (clo[1] + 1.0)) < 1e-4);

    // Pixel snap: OddSprite (15 px wide at 16 PPU) dragged by (+0.37, +0.41) must have BOTH left & right pixel edges on whole pixels.
    JAGE_CHECK(s.run("view.snap", obj({{"cell", j::Value(false)}, {"pixel", j::Value(true)}, {"neighbour", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(oid.str())})}})).ok);
    JAGE_CHECK(s.run("gizmo.drag", obj({
        {"x0", j::Value(400.0)}, {"y0", j::Value(300.0)},
        {"x", j::Value(400.0 + 0.37 / wpp)}, {"y", j::Value(300.0 - 0.41 / wpp)},
        {"handle", j::Value("move-xy")}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)},
    })).ok);
    double olo[2], ohi[2], opiv[2];
    JAGE_CHECK(ed::sprite_world_bounds_2d(s, *s.active()->doc, oid, olo, ohi, opiv));
    std::printf("    px snap 15px sprite bounds*16: [%.4f, %.4f] x [%.4f, %.4f]\n", olo[0] * 16.0, ohi[0] * 16.0, olo[1] * 16.0, ohi[1] * 16.0);
    JAGE_CHECK(on_whole_pixel(olo[0], 16.0) && on_whole_pixel(ohi[0], 16.0) && on_whole_pixel(olo[1], 16.0) && on_whole_pixel(ohi[1], 16.0));
    s.shutdown();
}
