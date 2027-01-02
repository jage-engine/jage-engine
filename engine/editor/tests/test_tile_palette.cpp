#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/plane.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/git.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/element.hpp"
#include "gizmo_batches.hpp"
#include "../src/tile_palette.hpp"
#include "scene_2d_overlay.hpp"

#ifndef JAGE_CLI_BINARY
#define JAGE_CLI_BINARY ""
#endif

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace ph = jage::physics;
namespace r = jage::renderer;
namespace sc = jage::scene;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// Writes a WxH RGBA PNG with distinct coloured 16x16 tiles so a grid slice yields cols * rows sprites.
std::vector<std::uint8_t> tile_sheet_png(std::uint32_t cols, std::uint32_t rows, std::uint32_t cell = 16) {
    a::Image img;
    img.width = cols * cell;
    img.height = rows * cell;
    img.pixels.resize(std::size_t{img.width} * img.height * 4, 255);
    for (std::uint32_t ry = 0; ry < rows; ++ry) {
        for (std::uint32_t rx = 0; rx < cols; ++rx) {
            const std::uint32_t idx = ry * cols + rx;
            const std::uint8_t cr = static_cast<std::uint8_t>(40 + (idx * 53) % 190);
            const std::uint8_t cg = static_cast<std::uint8_t>(50 + (idx * 97) % 180);
            const std::uint8_t cb = static_cast<std::uint8_t>(60 + (idx * 131) % 170);
            for (std::uint32_t py = 0; py < cell; ++py) {
                for (std::uint32_t px = 0; px < cell; ++px) {
                    const std::size_t off = (static_cast<std::size_t>(ry * cell + py) * img.width + (rx * cell + px)) * 4;
                    const bool rim = px == 0 || py == 0 || px + 1 == cell || py + 1 == cell;
                    img.pixels[off + 0] = rim ? static_cast<std::uint8_t>(cr / 2) : cr;
                    img.pixels[off + 1] = rim ? static_cast<std::uint8_t>(cg / 2) : cg;
                    img.pixels[off + 2] = rim ? static_cast<std::uint8_t>(cb / 2) : cb;
                    img.pixels[off + 3] = 255;
                }
            }
        }
    }
    return a::encode_png(img);
}

bool create_sliced_sheet(ed::Session& s, const std::string& root, const std::string& rel, std::uint32_t cols, std::uint32_t rows, std::uint32_t cell = 16) {
    if (!p::create_directories(p::join(root, "assets/sprites"))) return false;
    if (!p::write_file(p::join(root, "assets/" + rel), tile_sheet_png(cols, rows, cell))) return false;
    if (!s.run("asset.scan").ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("sprite_mode")}, {"value", j::Value("multiple")}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(static_cast<double>(cell))}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("filter_mode")}, {"value", j::Value("point")}})).ok) return false;
    const ed::CommandResult sl = s.run("sprite.slice", obj({
        {"path", j::Value(rel)},
        {"mode", j::Value("grid")},
        {"cell", j::Value(j::Array{j::Value(static_cast<std::int64_t>(cell)), j::Value(static_cast<std::int64_t>(cell))})},
        {"preview", j::Value(false)},
    }));
    if (!sl.ok) return false;
    return s.run("asset.scan").ok;
}

std::map<std::string, std::vector<std::uint8_t>> snapshot_files(const std::string& dir) {
    std::map<std::string, std::vector<std::uint8_t>> out;
    const auto walk = [&](const auto& self, const std::string& cur, const std::string& prefix) -> void {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(cur, entries)) return;
        for (const p::FileInfo& e : entries) {
            const std::string full = p::join(cur, e.name);
            const std::string rel = prefix.empty() ? e.name : (prefix + "/" + e.name);
            if (e.directory) {
                self(self, full, rel);
            } else {
                std::vector<std::uint8_t> bytes;
                if (p::read_file(full, bytes)) out[rel] = std::move(bytes);
            }
        }
    };
    walk(walk, dir, "");
    return out;
}

bool copy_tree(const std::string& src, const std::string& dst) {
    if (!p::create_directories(dst)) return false;
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(src, entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string sfull = p::join(src, e.name);
        const std::string dfull = p::join(dst, e.name);
        if (e.directory) {
            if (!copy_tree(sfull, dfull)) return false;
        } else {
            std::vector<std::uint8_t> bytes;
            if (!p::read_file(sfull, bytes) || !p::write_file(dfull, bytes)) return false;
        }
    }
    return true;
}

// Acceptance 1 + Acceptance 6: walking from a sliced image to a painted two-layer room by UI events alone produces
// equal bytes on disk to building the same room by tile.* commands; also measures click-to-seen and 1,000-cell stroke times.
JAGE_TEST(tile_palette, image_to_two_layer_painted_room_by_events_equals_commands_byte_for_byte) {
    const jage::test::TempDir dir("editor-tile-palette-walk", false);
    const std::string base = dir.child("base");
    const std::string ev_proj = dir.child("events");
    const std::string cmd_proj = dir.child("commands");
    std::string error;
    JAGE_CHECK(sc::Project::create(base, "Room2D", error));

    // Prepare identical starting project with a 2x2 sliced tile sheet and empty flat scene.
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(base, error));
        JAGE_CHECK(create_sliced_sheet(s, base, "sprites/room.png", 2, 2, 16));
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("room")}, {"camera_and_light", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }
    JAGE_CHECK(copy_tree(base, ev_proj) && copy_tree(base, cmd_proj));

    // --- Walk A: Events alone (drop sliced sheet -> create 2 layers -> tools via keys -> paint room -> save) ---
    double click_to_seen_ms = 0.0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(ev_proj, error));
        app.set_size(1440, 900);
        app.set_dpi(1.0f);
        JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("room")}})).ok);
        JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(4.0)}, {"y", j::Value(3.0)}, {"ortho_size", j::Value(6.0)}})).ok);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("tile_palette")}})).ok);
        JAGE_CHECK(app.frame(0.016f));

        const auto find_el = [&](std::string_view name) -> jage::ui::Element* {
            return app.main_window().doc ? app.main_window().doc->root().find(name) : nullptr;
        };

        // 1. Drop the sliced sheet onto the empty Tile Palette window to create room.tileset.json.
        jage::ui::Element* drop = find_el("tile-palette-drop");
        JAGE_CHECK(drop != nullptr && drop->on_drag_over && drop->on_drop);
        if (drop == nullptr || !drop->on_drop) { s.shutdown(); return; }
        jage::ui::DragData dd;
        dd.type = "assets";
        dd.items = {"sprites/room.png"};
        jage::ui::DragEvent over{.data = dd, .x = 10.0f, .y = 10.0f, .verb = {}};
        drop->on_drag_over(*drop, over);
        JAGE_CHECK(over.accepted);
        jage::ui::DragEvent dropped{.data = dd, .x = 10.0f, .y = 10.0f, .verb = {}};
        drop->on_drop(*drop, dropped);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(p::exists(p::join(ev_proj, "assets/tilesets/room.tileset.json")));

        // 2. Click "+ Layer" twice for Layer 1 (Ground) and Layer 2 (Decor).
        for (int i = 0; i < 2; ++i) {
            jage::ui::Element* add_btn = find_el("tile-layer-add");
            JAGE_CHECK(add_btn != nullptr && add_btn->on_click);
            if (add_btn == nullptr || !add_btn->on_click) { s.shutdown(); return; }
            add_btn->on_click(*add_btn);
            JAGE_CHECK(app.frame(0.016f));
        }

        // Select Layer 0 (first created layer) as active by clicking its row.
        jage::ui::Element* row0 = find_el("tile-layer-row-0");
        JAGE_CHECK(row0 != nullptr && row0->on_click);
        if (row0 != nullptr && row0->on_click) row0->on_click(*row0);
        JAGE_CHECK(app.frame(0.016f));

        // Helper: send key event to main window, and project cell center (cx + 0.5, cy + 0.5) to viewport canvas.
        const auto send_key = [&](p::Key k, bool shift = false) {
            p::Event ev;
            ev.window = app.main_window().window;
            ev.type = p::EventType::KeyDown;
            ev.key = k;
            ev.mods.shift = shift;
            app.handle_event(ev);
            JAGE_CHECK(app.frame(0.016f));
        };
        const auto cell_to_canvas = [&](int cx, int cy, jage::ui::Rect& cr, float& px, float& py) {
            jage::ui::Element* canvas = find_el("viewport-canvas");
            JAGE_CHECK(canvas != nullptr);
            cr = canvas != nullptr ? canvas->box().world : jage::ui::Rect{0, 0, 800, 600};
            const float pt[3] = {static_cast<float>(cx) + 0.5f, static_cast<float>(cy) + 0.5f, 0.0f};
            float depth = 0.0f;
            JAGE_CHECK(ed::world_to_view(ed::effective_scene_camera(s, cr.width, cr.height), cr.width, cr.height, pt, px, py, depth));
        };
        const auto drag_cells = [&](int x0, int y0, int x1, int y1) {
            jage::ui::Rect cr{};
            float sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
            cell_to_canvas(x0, y0, cr, sx0, sy0);
            cell_to_canvas(x1, y1, cr, sx1, sy1);
            const jage::ui::PointerEventRef evs[3] = {
                {"down", cr.x + sx0, cr.y + sy0, 1},
                {"move", cr.x + sx1, cr.y + sy1, 1},
                {"up", cr.x + sx1, cr.y + sy1, 1},
            };
            for (const jage::ui::PointerEventRef& ev : evs) {
                jage::ui::Element* c = find_el("viewport-canvas");
                JAGE_CHECK(c != nullptr && c->on_pointer);
                if (c != nullptr && c->on_pointer) c->on_pointer(*c, ev);
            }
            JAGE_CHECK(app.frame(0.016f));
        };

        // 3. Click tile 1 in palette, press U (Rectangle) and drag (0,0)..(7,5) to paint the floor.
        jage::ui::Element* t1 = find_el("tile-cell-1");
        JAGE_CHECK(t1 != nullptr && t1->on_click);
        if (t1 != nullptr && t1->on_click) t1->on_click(*t1);
        send_key(p::Key::U);
        drag_cells(0, 0, 7, 5);

        // 4. Select Layer 1 (Decor), pick tile 2, press L (Line) to draw top wall (0,5)..(7,5), turn CW with ], press B (Brush) to paint corner (1,1) and measure click-to-seen latency.
        jage::ui::Element* row1 = find_el("tile-layer-row-1");
        JAGE_CHECK(row1 != nullptr && row1->on_click);
        if (row1 != nullptr && row1->on_click) row1->on_click(*row1);
        JAGE_CHECK(app.frame(0.016f));
        jage::ui::Element* t2 = find_el("tile-cell-2");
        JAGE_CHECK(t2 != nullptr && t2->on_click);
        if (t2 != nullptr && t2->on_click) t2->on_click(*t2);
        send_key(p::Key::L);
        drag_cells(0, 5, 7, 5);

        send_key(p::Key::RightBracket);  // turn CW 90 deg (turn = 3)
        send_key(p::Key::B);             // Brush
        const bool draw_gpu = jage::test::has_native_backend();
        if (draw_gpu) JAGE_CHECK(ed::scene_view(s).render_now(error));
        const std::int64_t t_click = p::monotonic_ns();
        drag_cells(1, 1, 1, 1);
        if (draw_gpu) {
            JAGE_CHECK(ed::scene_view(s).render_now(error, false));
            const jage::test::HangDeadline see_wait(5.0);
            while (ed::scene_view(s).edit_tile_stats().pending > 0 && see_wait.open()) {
                JAGE_CHECK(app.frame(0.016f));
                JAGE_CHECK(ed::scene_view(s).render_now(error, false));
            }
        }
        click_to_seen_ms = static_cast<double>(p::monotonic_ns() - t_click) / 1e6;

        // Verify hover preview draws before click when pointer moves over canvas.
        {
            jage::ui::Rect cr{};
            float hx = 0.0f, hy = 0.0f;
            cell_to_canvas(3, 3, cr, hx, hy);
            jage::ui::Element* c = find_el("viewport-canvas");
            JAGE_CHECK(c != nullptr && c->on_pointer);
            if (c != nullptr && c->on_pointer) {
                jage::ui::PointerEventRef mv{"move", cr.x + hx, cr.y + hy, 0};
                c->on_pointer(*c, mv);
            }
            jage::ui::DrawList dl;
            std::vector<ed::PlacedLabel> labels;
            ed::paint_gizmo_batches(s, dl, cr, false, labels);
            const ed::GizmoBatches& gb = ed::collect_gizmos(s, cr.width, cr.height);
            bool has_tile_preview = false;
            for (const ed::GizmoBatch* b : gb.drawn) {
                for (const ed::GizmoPrimitive& p : b->primitives) {
                    if (b->instances[p.row].type == "TilePreview") has_tile_preview = true;
                }
            }
            JAGE_CHECK(dl.draw_count() > 0 && has_tile_preview);
        }

        // Verify dim-other-layers toggle works without dirtying scene.
        jage::ui::Element* dim_btn = find_el("tile-layers-dim");
        JAGE_CHECK(dim_btn != nullptr && dim_btn->on_click);
        if (dim_btn != nullptr && dim_btn->on_click) dim_btn->on_click(*dim_btn);
        JAGE_CHECK(app.frame(0.016f));

        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }

    // --- Walk B: Commands alone (exact same room via tile.* commands) ---
    double stroke_1000_ms = 0.0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(cmd_proj, error));
        JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("room")}})).ok);

        const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("room")}, {"from_sheet", j::Value("sprites/room.png")}}));
        JAGE_CHECK(ts.ok);
        const std::string ts_id = ts.ok && ts.value.find("id") != nullptr ? ts.value.find("id")->as_string() : std::string();

        const ed::CommandResult l0 = s.run("tile.layer.new", obj({{"tileset", j::Value(ts_id)}}));
        const ed::CommandResult l1 = s.run("tile.layer.new", obj({{"tileset", j::Value(ts_id)}}));
        JAGE_CHECK(l0.ok && l1.ok);
        const std::string l0_id = l0.ok ? l0.value.find("created")->as_string() : std::string();
        const std::string l1_id = l1.ok ? l1.value.find("created")->as_string() : std::string();

        JAGE_CHECK(s.run("tile.rect", obj({{"layer", j::Value(l0_id)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(7)}, {"y1", j::Value(5)}, {"tile", j::Value(1)}, {"turn", j::Value(0)}})).ok);
        JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(l1_id)}, {"x0", j::Value(0)}, {"y0", j::Value(5)}, {"x1", j::Value(7)}, {"y1", j::Value(5)}, {"tile", j::Value(2)}, {"turn", j::Value(0)}})).ok);
        JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(l1_id)}, {"x", j::Value(1)}, {"y", j::Value(1)}, {"tile", j::Value(2)}, {"turn", j::Value(3)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);

        // Measure a 1,000-cell brush stroke as one undo step (Acceptance 6).
        j::Array stroke_cells;
        stroke_cells.reserve(1000);
        for (int i = 0; i < 1000; ++i) {
            stroke_cells.emplace_back(j::Array{j::Value(i % 50), j::Value(10 + i / 50), j::Value(1 + (i % 4)), j::Value(i % 8)});
        }
        const std::size_t undo_before = s.active()->undo->undo_count();
        const std::int64_t t0 = p::monotonic_ns();
        const ed::CommandResult st = s.run("tile.paint", obj({{"layer", j::Value(l0_id)}, {"cells", j::Value(std::move(stroke_cells))}}));
        stroke_1000_ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        JAGE_CHECK(st.ok && s.active()->undo->undo_count() == undo_before + 1);
        JAGE_CHECK(s.run("edit.undo").ok);
        s.shutdown();
    }

    // Compare tileset file and every saved scene file byte for byte.
    std::vector<std::uint8_t> ev_ts, cmd_ts;
    JAGE_CHECK(p::read_file(p::join(ev_proj, "assets/tilesets/room.tileset.json"), ev_ts));
    JAGE_CHECK(p::read_file(p::join(cmd_proj, "assets/tilesets/room.tileset.json"), cmd_ts));
    JAGE_CHECK(ev_ts == cmd_ts);

    const auto ev_scene = snapshot_files(p::join(ev_proj, "scenes/room"));
    const auto cmd_scene = snapshot_files(p::join(cmd_proj, "scenes/room"));
    JAGE_CHECK(!ev_scene.empty() && ev_scene == cmd_scene);
    std::printf("    tile palette walk: click_to_seen=%.2f ms, stroke_1000=%.2f ms, scene_files=%zu (equal bytes)\n",
                click_to_seen_ms, stroke_1000_ms, ev_scene.size());
}

// Acceptance 2: Fill stops at the borders of the layer's used area and says so; a fill over 100,000 cells does not stall a frame.
JAGE_TEST(tile_palette, fill_stops_at_used_area_borders_and_100k_cell_fill_never_stalls_a_frame) {
    const jage::test::TempDir dir("editor-tile-palette-fill", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Fill2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    app.set_size(1280, 720);
    app.set_dpi(1.0f);
    JAGE_CHECK(create_sliced_sheet(s, root, "sprites/fill.png", 2, 1, 16));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("fill")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);

    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("fill")}, {"from_sheet", j::Value("sprites/fill.png")}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.ok ? ts.value.find("id")->as_string() : std::string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("FillLayer")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const std::string lay_id = lay.ok ? lay.value.find("created")->as_string() : std::string();

    // 1. Open region inside a used area: two corner markers define used area [0..10] x [0..10].
    // Filling at (5, 5) must stop at the border of [0..10] x [0..10], report clamped=true and say so.
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lay_id)}, {"cells", j::Value(j::Array{j::Value(j::Array{j::Value(0), j::Value(0), j::Value(1)}), j::Value(j::Array{j::Value(10), j::Value(10), j::Value(1)})})}})).ok);
    const ed::CommandResult bounded = s.run("tile.fill", obj({{"layer", j::Value(lay_id)}, {"x", j::Value(5)}, {"y", j::Value(5)}, {"tile", j::Value(2)}}));
    JAGE_CHECK(bounded.ok);
    if (bounded.ok) {
        const j::Value* clamped = bounded.value.find("clamped");
        const j::Value* changed = bounded.value.find("changed");
        const j::Value* msg = bounded.value.find("message");
        JAGE_CHECK(clamped != nullptr && clamped->as_bool());
        JAGE_CHECK(changed != nullptr && changed->as_int() == 11 * 11 - 2);
        JAGE_CHECK(msg != nullptr && msg->as_string().find("border") != std::string::npos);
    }
    // Cell (11, 5) outside used area must remain empty (0).
    const ed::CommandResult out_pick = s.run("tile.pick", obj({{"layer", j::Value(lay_id)}, {"x", j::Value(11)}, {"y", j::Value(5)}, {"select", j::Value(false)}}));
    JAGE_CHECK(out_pick.ok && out_pick.value.find("tile")->as_int() == 0);
    JAGE_CHECK(s.run("edit.undo").ok);

    // 2. Enclosed 320 x 320 interior (= 102,400 cells) filled interactively via Fill tool without stalling a frame.
    const ed::CommandResult big = s.run("tile.layer.new", obj({{"name", j::Value("BigFill")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(big.ok);
    const std::string big_id = big.ok ? big.value.find("created")->as_string() : std::string();
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(big_id)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(321)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(big_id)}, {"x0", j::Value(0)}, {"y0", j::Value(321)}, {"x1", j::Value(321)}, {"y1", j::Value(321)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(big_id)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(0)}, {"y1", j::Value(321)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(big_id)}, {"x0", j::Value(321)}, {"y0", j::Value(0)}, {"x1", j::Value(321)}, {"y1", j::Value(321)}, {"tile", j::Value(1)}})).ok);

    // Position camera over (160, 160), open Tile Palette, select tile 2 and Fill (G), click cell (160, 160).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(160.5)}, {"y", j::Value(160.5)}, {"ortho_size", j::Value(12.0)}})).ok);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("tile_palette")}})).ok);
    JAGE_CHECK(app.frame(0.016f));

    jage::ui::Element* t2 = app.main_window().doc ? app.main_window().doc->root().find("tile-cell-2") : nullptr;
    JAGE_CHECK(t2 != nullptr && t2->on_click);
    if (t2 != nullptr && t2->on_click) t2->on_click(*t2);
    jage::ui::Element* g_btn = app.main_window().doc ? app.main_window().doc->root().find("tile-tool-fill") : nullptr;
    JAGE_CHECK(g_btn != nullptr && g_btn->on_click);
    if (g_btn != nullptr && g_btn->on_click) g_btn->on_click(*g_btn);
    JAGE_CHECK(app.frame(0.016f));

    const std::size_t undo_before = s.active()->undo->undo_count();
    const bool draw_gpu = jage::test::has_native_backend();
    if (draw_gpu) JAGE_CHECK(ed::scene_view(s).render_now(error));
    jage::ui::Element* canvas = app.main_window().doc ? app.main_window().doc->root().find("viewport-canvas") : nullptr;
    JAGE_CHECK(canvas != nullptr && canvas->on_pointer);
    double sum_frame_ms = 0.0, max_frame_ms = 0.0;
    int frames_taken = 0;
    int fill_attempt = 0;
    auto measure_fill = [&]() -> double {
        if (fill_attempt > 0) {
            JAGE_CHECK(s.run("edit.undo", obj({})).ok);
            JAGE_CHECK(app.frame(0.016f));
            if (draw_gpu) JAGE_CHECK(ed::scene_view(s).render_now(error, false));
        }
        ++fill_attempt;
        sum_frame_ms = 0.0;
        max_frame_ms = 0.0;
        frames_taken = 0;
        const std::size_t undo_before_attempt = s.active()->undo->undo_count();
        if (canvas != nullptr && canvas->on_pointer) {
            const jage::ui::Rect cr = canvas->box().world;
            const float pt[3] = {160.5f, 160.5f, 0.0f};
            float sx = 0.0f, sy = 0.0f, dep = 0.0f;
            JAGE_CHECK(ed::world_to_view(ed::effective_scene_camera(s, cr.width, cr.height), cr.width, cr.height, pt, sx, sy, dep));

            const std::int64_t t_down = p::monotonic_ns();
            jage::ui::PointerEventRef down{"down", cr.x + sx, cr.y + sy, 1};
            jage::ui::PointerEventRef up{"up", cr.x + sx, cr.y + sy, 1};
            canvas->on_pointer(*canvas, down);
            canvas->on_pointer(*canvas, up);
            max_frame_ms = std::max(max_frame_ms, static_cast<double>(p::monotonic_ns() - t_down) / 1e6);

            // Pump frames WITH Scene view actually rendered until the 102,400-cell fill settles into one undo step.
            const auto filling_now = [&]() {
                jage::ui::Element* st = app.main_window().doc ? app.main_window().doc->root().find("tile-palette-status") : nullptr;
                return st != nullptr && st->text().starts_with("filling");
            };
            jage::core::reset_frame_load_waits();
            const jage::core::FrameThread fill_frame("editor.tile_palette.fill");
            for (int f = 0; f < 600 && (s.active()->undo->undo_count() == undo_before_attempt || filling_now()); ++f) {
                const std::int64_t tf0 = p::monotonic_ns();
                JAGE_CHECK(app.frame(0.016f));
                if (draw_gpu) JAGE_CHECK(ed::scene_view(s).render_now(error, false));
                const double fms = static_cast<double>(p::monotonic_ns() - tf0) / 1e6;
                sum_frame_ms += fms;
                max_frame_ms = std::max(max_frame_ms, fms);
                ++frames_taken;
            }
            JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        }
        return max_frame_ms;
    };
    (void)jage::test::timing_bound("editor.tile_palette 102,400-cell interactive fill max frame", jage::test::Bound::Below, 33.0, "ms", measure_fill);

    JAGE_CHECK(s.active()->undo->undo_count() == undo_before + 1);
    const ed::CommandResult p_mid = s.run("tile.pick", obj({{"layer", j::Value(big_id)}, {"x", j::Value(160)}, {"y", j::Value(160)}, {"select", j::Value(false)}}));
    const ed::CommandResult p_corner = s.run("tile.pick", obj({{"layer", j::Value(big_id)}, {"x", j::Value(320)}, {"y", j::Value(320)}, {"select", j::Value(false)}}));
    JAGE_CHECK(p_mid.ok && p_mid.value.find("tile")->as_int() == 2);
    JAGE_CHECK(p_corner.ok && p_corner.value.find("tile")->as_int() == 2);
    const double mean_frame_ms = frames_taken > 0 ? sum_frame_ms / static_cast<double>(frames_taken) : 0.0;
    std::printf("    102,400-cell interactive fill DRAWN: frames=%d mean_frame=%.2f ms max_frame=%.2f ms\n", frames_taken, mean_frame_ms, max_frame_ms);
    s.shutdown();
}

// Acceptance 3: a layer with 1,000 different tiles, turned and mirrored, paints, saves, loads, plays, and its collision turns with it.
JAGE_TEST(tile_palette, thousand_turned_and_mirrored_tiles_paint_save_load_play_with_turned_collision) {
    const jage::test::TempDir dir("editor-tile-palette-1000", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Thousand2D", error));

    std::string sprite_id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(create_sliced_sheet(s, root, "sprites/base.png", 1, 1, 16));
        const a::AssetId sid = a::find_sprite(*s.assets(), "sprites/base.png#base_0");
        JAGE_CHECK(sid.valid());
        sprite_id = sid.str();

        // Build a 1,000-tile tileset: tile 1 = quarter_bl, tile 2 = slope_bl, tiles 3..1000 = full solid tiles.
        j::Array tiles;
        tiles.reserve(1000);
        for (int id = 1; id <= 1000; ++id) {
            const char* shape = id == 1 ? "quarter_bl" : (id == 2 ? "slope_bl" : "full");
            tiles.emplace_back(obj({
                {"id", j::Value(id)},
                {"name", j::Value("tile_" + std::to_string(id))},
                {"sprite", j::Value(sprite_id)},
                {"solid", j::Value(true)},
                {"shape", j::Value(shape)},
                {"order", j::Value(id - 1)},
            }));
        }
        const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("thousand")}, {"tiles", j::Value(std::move(tiles))}}));
        JAGE_CHECK(ts.ok && ts.value.find("tiles")->as_int() == 1000);
        const std::string ts_id = ts.ok ? ts.value.find("id")->as_string() : std::string();

        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("thousand")}, {"camera_and_light", j::Value(false)}})).ok);
        const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("World")}, {"tileset", j::Value(ts_id)}}));
        JAGE_CHECK(lay.ok);
        const std::string lay_id = lay.ok ? lay.value.find("created")->as_string() : std::string();
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lay_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("radius")}, {"value", j::Value(4)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lay_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("center")}, {"value", j::Value(j::Array{j::Value(20.0), j::Value(10.0)})}})).ok);

        // Paint all 1,000 distinct tile ids with turns 0..7 across rows 4..28 (40 cols x 25 rows = 1,000 cells).
        j::Array cells;
        cells.reserve(1024);
        for (int i = 0; i < 1000; ++i) {
            cells.emplace_back(j::Array{j::Value(i % 40), j::Value(4 + i / 40), j::Value(i + 1), j::Value(i % 8)});
        }
        // Row 0: tile 1 (quarter_bl) in turns 0..7 at x = 0, 2, 4, 6, 8, 10, 12, 14 for direct raycast verification.
        for (int turn = 0; turn < 8; ++turn) {
            cells.emplace_back(j::Array{j::Value(turn * 2), j::Value(0), j::Value(1), j::Value(turn)});
        }
        // Row 2: tile 2 (slope_bl) at x = 0 (turn 0, solid on bottom-left) and x = 4 (turn 4, mirrored X -> solid on bottom-right).
        cells.emplace_back(j::Array{j::Value(0), j::Value(2), j::Value(2), j::Value(0)});
        cells.emplace_back(j::Array{j::Value(4), j::Value(2), j::Value(2), j::Value(4)});
        JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lay_id)}, {"cells", j::Value(std::move(cells))}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }

    // Reopen in a fresh session, verify every tile id and turn survived save/load, start Play Mode, and raycast turned collisions.
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("thousand")}})).ok);
        // Spot check tile 1, 500, 1000 via tile.pick.
        for (const int idx : {0, 499, 999}) {
            const ed::CommandResult pk = s.run("tile.pick", obj({{"layer", j::Value("World")}, {"x", j::Value(idx % 40)}, {"y", j::Value(4 + idx / 40)}, {"select", j::Value(false)}}));
            JAGE_CHECK(pk.ok && pk.value.find("tile")->as_int() == idx + 1 && pk.value.find("turn")->as_int() == idx % 8);
        }

        JAGE_CHECK(s.run("play.start").ok && s.playing());
        JAGE_CHECK(s.run("play.step").ok);
        jage::ecs::World* w = s.world();
        JAGE_CHECK(w != nullptr);
        if (w != nullptr) {
            // Count streamed sprites: must be >= 1,000 + 10 = 1,010 and include rotated/mirrored transforms.
            jage::ecs::Query sq(*w, jage::ecs::QueryDesc{{jage::ecs::type_id<r::SpriteRenderer>()}, {}, {}, {}, false});
            std::size_t sprite_count = 0, flipped_count = 0, rotated_count = 0;
            for (const jage::ecs::ChunkView& ch : sq.chunks()) {
                const auto srs = ch.get_read<r::SpriteRenderer>();
                for (std::uint32_t i = 0; i < ch.count; ++i) {
                    ++sprite_count;
                    if (srs[i].flip_x) ++flipped_count;
                    if (const auto* t = w->get_read<sc::Transform>(ch.entities()[i]); t != nullptr && std::fabs(t->rotation.z) > 0.1f) ++rotated_count;
                }
            }
            JAGE_CHECK(sprite_count >= 1010 && flipped_count > 100 && rotated_count > 100);

            // Verify quarter_bl (tile 1) collision moves to the exact expected quadrant for every turn 0..7!
            // Center of cell (2*turn, 0) is (2*turn + 0.5, 0.5). Quarter center in local space starts at (-0.25, -0.25).
            for (int turn = 0; turn < 8; ++turn) {
                float lx = -0.25f, ly = -0.25f;
                if ((turn & 4) != 0) lx = -lx;
                const int rot = turn & 3;
                float rx = lx, ry = ly;
                if (rot == 1) { rx = -ly; ry = lx; }
                else if (rot == 2) { rx = -lx; ry = -ly; }
                else if (rot == 3) { rx = ly; ry = -lx; }
                const float cx = static_cast<float>(turn * 2) + 0.5f;
                const float cy = 0.5f;
                ph::Hit hit_yes, hit_no;
                const bool yes = ph::raycast_2d(*w, {cx + rx, cy + ry + 0.6f}, {0.0f, -1.0f}, 0.9f, hit_yes);
                const bool no = ph::raycast_2d(*w, {cx - rx, cy - ry + 0.15f}, {0.0f, -1.0f}, 0.3f, hit_no);
                JAGE_CHECK(yes && !no);
            }

            // Verify slope_bl (tile 2) convex triangle turns and mirrors: turn 0 solid bottom-left, turn 4 solid bottom-right.
            ph::Hit h;
            JAGE_CHECK(ph::raycast_2d(*w, {0.2f, 2.9f}, {0.0f, -1.0f}, 0.35f, h));
            JAGE_CHECK(!ph::raycast_2d(*w, {0.8f, 2.9f}, {0.0f, -1.0f}, 0.35f, h));
            JAGE_CHECK(!ph::raycast_2d(*w, {4.2f, 2.9f}, {0.0f, -1.0f}, 0.35f, h));
            JAGE_CHECK(ph::raycast_2d(*w, {4.8f, 2.9f}, {0.0f, -1.0f}, 0.35f, h));
        }
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}

// Acceptance 4: two git branches painting different rows of the same 16x16 block merge without a conflict.
JAGE_TEST(tile_palette, two_git_branches_painting_different_rows_of_one_block_merge_without_conflict) {
    const jage::test::GitIsolation isolated;
    const jage::test::TempDir dir("editor-tile-palette-merge", false);
    const std::string root = dir.child("repo");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Merge2D", error));

    const auto git = [&](std::vector<std::string_view> args) -> bool {
        std::vector<std::string_view> full{"-C", root};
        full.insert(full.end(), args.begin(), args.end());
        p::ProcessResult res;
        return jage::test::run_process("git", full, res, 0) && res.exit_code == 0;
    };

    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(create_sliced_sheet(s, root, "sprites/m.png", 2, 1, 16));
        const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("m")}, {"from_sheet", j::Value("sprites/m.png")}}));
        JAGE_CHECK(ts.ok);
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("merge")}, {"camera_and_light", j::Value(false)}})).ok);
        const std::string m_ts_id = ts.ok && ts.value.find("id") != nullptr ? ts.value.find("id")->as_string() : std::string();
        const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Map")}, {"tileset", j::Value(m_ts_id)}}));
        JAGE_CHECK(lay.ok);
        // Paint row 0 in base commit so block (0, 0) exists on both branches.
        JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value("Map")}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(15)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }

    JAGE_CHECK(git({"init", "-q", "-b", "main"}));
    JAGE_CHECK(git({"config", "user.email", "test@jage.local"}));
    JAGE_CHECK(git({"config", "user.name", "Test"}));
    JAGE_CHECK(git({"add", "-A"}));
    JAGE_CHECK(git({"commit", "-q", "-m", "base"}));

    // Branch A paints row 2 of block (0, 0).
    JAGE_CHECK(git({"checkout", "-q", "-b", "branch-a"}));
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("merge")}})).ok);
        JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value("Map")}, {"x0", j::Value(2)}, {"y0", j::Value(2)}, {"x1", j::Value(10)}, {"y1", j::Value(2)}, {"tile", j::Value(2)}, {"turn", j::Value(1)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }
    JAGE_CHECK(git({"add", "-A"}) && git({"commit", "-q", "-m", "paint row 2"}));

    // Branch B paints row 12 of the exact same block (0, 0).
    JAGE_CHECK(git({"checkout", "-q", "-b", "branch-b", "main"}));
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("merge")}})).ok);
        JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value("Map")}, {"x0", j::Value(4)}, {"y0", j::Value(12)}, {"x1", j::Value(14)}, {"y1", j::Value(12)}, {"tile", j::Value(2)}, {"turn", j::Value(5)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }
    JAGE_CHECK(git({"add", "-A"}) && git({"commit", "-q", "-m", "paint row 12"}));

    // Merge branch-a into branch-b: must succeed cleanly with zero conflicts!
    JAGE_CHECK(git({"merge", "--no-edit", "-q", "branch-a"}));

    // Reopen merged scene and verify row 0, row 2 (turn 1), and row 12 (turn 5) are all intact.
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("merge")}})).ok);
        const ed::CommandResult r0 = s.run("tile.pick", obj({{"layer", j::Value("Map")}, {"x", j::Value(5)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
        const ed::CommandResult r2 = s.run("tile.pick", obj({{"layer", j::Value("Map")}, {"x", j::Value(5)}, {"y", j::Value(2)}, {"select", j::Value(false)}}));
        const ed::CommandResult r12 = s.run("tile.pick", obj({{"layer", j::Value("Map")}, {"x", j::Value(8)}, {"y", j::Value(12)}, {"select", j::Value(false)}}));
        JAGE_CHECK(r0.ok && r0.value.find("tile")->as_int() == 1 && r0.value.find("turn")->as_int() == 0);
        JAGE_CHECK(r2.ok && r2.value.find("tile")->as_int() == 2 && r2.value.find("turn")->as_int() == 1);
        JAGE_CHECK(r12.ok && r12.value.find("tile")->as_int() == 2 && r12.value.find("turn")->as_int() == 5);
        s.shutdown();
    }
}

// Acceptance 5: a pre-tileset v1 scene with TileLayer2D.tileset entity ref + 256-char TileChunk2D opens, saves unchanged, and plays with exact hashes.
JAGE_TEST(tile_palette, legacy_pre_tileset_project_opens_plays_and_hashes_unchanged) {
    const jage::test::TempDir dir("editor-tile-palette-legacy", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Legacy2D", error));

    std::string sp_id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(create_sliced_sheet(s, root, "sprites/old.png", 1, 1, 16));
        sp_id = a::find_sprite(*s.assets(), "sprites/old.png#old_0").str();
        JAGE_CHECK(!sp_id.empty());
        s.shutdown();
    }

    // Write an authentic v1 scene in canonical jage-scene v2 JSON: shared TileRule2D library referenced by v1 TileLayer2D.tileset + 256-char TileChunk2D.
    const std::string sc_dir = p::join(root, "scenes/legacy");
    const std::string obj_dir = p::join(sc_dir, "objects");
    JAGE_CHECK(p::create_directories(obj_dir));
    const std::string cells(256, 'x');
    const auto write_canon = [&](const std::string& path, const std::string& raw) -> bool {
        j::Value parsed;
        j::ParseError pe;
        return j::parse(raw, parsed, pe) && p::write_text(path, j::write(parsed) + "\n");
    };
    const std::string scene_json =
        "{\"format\":\"jage-scene\",\"version\":" + std::to_string(sc::kSceneFormatVersion) + ",\"name\":\"legacy\",\"kind\":\"scene\","
        "\"singletons\":{},\"objects\":[\"aaaaab\",\"aaaaad\"],\"next_id\":6}";
    const std::string lib_json =
        "{\"id\":\"aaaaab\",\"stable\":\"0001000000000001\",\"name\":\"SharedRules\",\"components\":{},\"children\":["
        "{\"id\":\"aaaaac\",\"stable\":\"0001000000000002\",\"name\":\"RuleX\",\"components\":{"
        "\"TileRule2D\":{\"$v\":1,\"symbol\":\"x\",\"mask\":256,\"sprite\":\"" + sp_id + "\",\"prefab\":\"\",\"solid\":true}"
        "},\"children\":[]}]}";
    const std::string layer_json =
        "{\"id\":\"aaaaad\",\"stable\":\"0001000000000003\",\"name\":\"LegacyLayer\",\"components\":{"
        "\"TileLayer2D\":{\"$v\":1,\"focus\":\"\",\"tileset\":\"aaaaab\",\"origin\":[0.0,0.0],\"center\":[8.0,8.0],"
        "\"cell_size\":1.0,\"depth\":0.0,\"radius\":1,\"sorting_layer\":0,\"order\":0}"
        "},\"children\":["
        "{\"id\":\"aaaaae\",\"stable\":\"0001000000000004\",\"name\":\"Chunk0\",\"components\":{"
        "\"TileChunk2D\":{\"$v\":1,\"x\":0,\"y\":0,\"cells\":\"" + cells + "\"}"
        "},\"children\":[]}]}";
    JAGE_CHECK(write_canon(p::join(sc_dir, "scene.json"), scene_json));
    JAGE_CHECK(write_canon(p::join(obj_dir, "aaaaab.json"), lib_json));
    JAGE_CHECK(write_canon(p::join(obj_dir, "aaaaad.json"), layer_json));

    // Register scene in project.json.
    {
        std::string ptxt;
        JAGE_CHECK(p::read_text(p::join(root, "project.json"), ptxt));
        j::Value pv;
        j::ParseError pe;
        JAGE_CHECK(j::parse(ptxt, pv, pe));
        j::Array& docs = pv.set("documents", pv.find("documents") ? *pv.find("documents") : j::Value(j::Array{})).as_array();
        docs.emplace_back(obj({{"name", j::Value("legacy")}, {"kind", j::Value("scene")}, {"path", j::Value("scenes/legacy")}}));
        JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(pv)));
    }

    const auto before = snapshot_files(sc_dir);

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("legacy")}})).ok);
    JAGE_CHECK(s.run("scene.save").ok);
    JAGE_CHECK(snapshot_files(sc_dir) == before);

    JAGE_CHECK(s.run("play.start").ok && s.playing());
    JAGE_CHECK(s.run("play.step").ok);
    JAGE_CHECK(s.world() != nullptr);
    if (s.world() != nullptr) {
        ph::TileStats stats;
        std::string terr;
        JAGE_CHECK(ph::stream_tiles(*s.world(), stats, terr) && stats.resident == 1);
        ph::Hit hit;
        JAGE_CHECK(ph::raycast_2d(*s.world(), {8.0f, 18.0f}, {0.0f, -1.0f}, 4.0f, hit) && std::fabs(hit.distance - 2.0f) < 0.01f);
    }
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Definition of Done: all 9 tile.* commands work identically via MCP and CLI with 1-step Undo.
JAGE_TEST(tile_palette, cli_and_mcp_twins_for_all_nine_tile_commands_and_single_undo_steps) {
    const jage::test::TempDir dir("editor-tile-palette-twins", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Twins2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(create_sliced_sheet(s, root, "sprites/tw.png", 2, 1, 16));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("twins")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("scene.save").ok);

    ed::McpServer mcp(s);
    const auto call_mcp = [&](const std::string& name, const std::string& args_json) {
        const std::string req = R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + args_json + "}}";
        const std::string res = mcp.handle(req);
        JAGE_CHECK(res.find("\"isError\":true") == std::string::npos);
        return res;
    };

    const std::string ts_mcp = call_mcp("tile.set.new", R"({"name":"tw","from_sheet":"sprites/tw.png"})");
    JAGE_CHECK(ts_mcp.find("tw.tileset.json") != std::string::npos);
    const std::string lay_mcp = call_mcp("tile.layer.new", R"({"name":"L1","tileset":"assets/tilesets/tw.tileset.json"})");
    JAGE_CHECK(lay_mcp.find("L1") != std::string::npos);

    const std::size_t u0 = s.active()->undo->undo_count();
    (void)call_mcp("tile.rect", R"({"layer":"L1","x0":0,"y0":0,"x1":4,"y1":4,"tile":1,"turn":0})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 1);
    (void)call_mcp("tile.erase", R"({"layer":"L1","x0":1,"y0":1,"x1":3,"y1":3})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 2);
    (void)call_mcp("tile.fill", R"({"layer":"L1","x":2,"y":2,"tile":2,"turn":2})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 3);
    (void)call_mcp("tile.line", R"({"layer":"L1","x0":0,"y0":6,"x1":4,"y1":6,"tile":1,"turn":1})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 4);
    (void)call_mcp("tile.paint", R"({"layer":"L1","x":5,"y":5,"tile":2,"turn":4})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 5);
    const std::string pk_mcp = call_mcp("tile.pick", R"({"layer":"L1","x":5,"y":5})");
    JAGE_CHECK(pk_mcp.find("\\\"tile\\\": 2") != std::string::npos && pk_mcp.find("\\\"turn\\\": 4") != std::string::npos);
    (void)call_mcp("tile.move", R"({"layer":"L1","x0":0,"y0":6,"x1":4,"y1":6,"dx":0,"dy":2})");
    JAGE_CHECK(s.active()->undo->undo_count() == u0 + 6);
    JAGE_CHECK(s.run("edit.undo").ok);
    const ed::CommandResult after_undo = s.run("tile.pick", obj({{"layer", j::Value("L1")}, {"x", j::Value(0)}, {"y", j::Value(8)}, {"select", j::Value(false)}}));
    JAGE_CHECK(after_undo.ok && after_undo.value.find("tile")->as_int() == 0);
    JAGE_CHECK(s.run("scene.save").ok);
    s.shutdown();

    // CLI twin verification for tile.paint, tile.pick, tile.erase on the saved scene.
    p::ProcessResult cli;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "tile.paint", "--project", root, "--scene", "twins", "layer=L1", "x=7", "y=7", "tile=2", "turn=6"}, cli, 0));
    JAGE_CHECK(cli.stdout_text.find("\"changed\": 1") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "tile.pick", "--project", root, "--scene", "twins", "layer=L1", "x=7", "y=7"}, cli, 0));
    JAGE_CHECK(cli.stdout_text.find("\"tile\": 2") != std::string::npos && cli.stdout_text.find("\"turn\": 6") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "tile.erase", "--project", root, "--scene", "twins", "layer=L1", "x=7", "y=7"}, cli, 0));
    JAGE_CHECK(cli.stdout_text.find("\"changed\": 1") != std::string::npos);
}

// Form checks: icon tool/turn buttons, plain stamp readout, left-aligned layer rows with double-click rename,
// readable_label splitting 2D/3D cleanly ("Light 2D", "Camera 2D", "Tile Layer 2D"), and zero dark seam between plain solid tiles.
JAGE_TEST(tile_palette, palette_form_icons_readout_rename_2d_labels_and_seamless_plain_tiles) {
    // 1. readable_label keeps 2D and 3D together as one word.
    JAGE_CHECK(ed::readable_label("Light2D") == "Light 2D");
    JAGE_CHECK(ed::readable_label("Camera2D") == "Camera 2D");
    JAGE_CHECK(ed::readable_label("TileLayer2D") == "Tile Layer 2D");
    JAGE_CHECK(ed::readable_label("TileChunk2D") == "Tile Chunk 2D");
    JAGE_CHECK(ed::readable_label("Occluder2D") == "Occluder 2D");
    JAGE_CHECK(ed::readable_label("Body2D") == "Body 2D");
    JAGE_CHECK(ed::readable_label("Parallax2D") == "Parallax 2D");
    JAGE_CHECK(ed::readable_label("Audio3D") == "Audio 3D");
    JAGE_CHECK(ed::readable_label("light_2d") == "Light 2D");

    const jage::test::TempDir dir("editor-tile-palette-form", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Form2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    app.set_size(1280, 720);
    app.set_dpi(1.0f);

    // Build a plain solid-colour 32x32 sheet (2x2 tiles of 16x16, NO dark border pixels).
    a::Image solid;
    solid.width = 32;
    solid.height = 32;
    solid.pixels.resize(32u * 32u * 4u);
    for (std::size_t i = 0; i < solid.pixels.size(); i += 4) {
        solid.pixels[i + 0] = 64;
        solid.pixels[i + 1] = 180;
        solid.pixels[i + 2] = 210;
        solid.pixels[i + 3] = 255;
    }
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/plain.png"), a::encode_png(solid)));
    JAGE_CHECK(s.run("asset.scan").ok);
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("sprites/plain.png")}, {"field", j::Value("sprite_mode")}, {"value", j::Value("multiple")}})).ok);
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("sprites/plain.png")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(16.0)}})).ok);
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("sprites/plain.png")}, {"field", j::Value("filter_mode")}, {"value", j::Value("point")}})).ok);
    JAGE_CHECK(s.run("sprite.slice", obj({{"path", j::Value("sprites/plain.png")}, {"mode", j::Value("grid")},
                                          {"cell", j::Value(j::Array{j::Value(16), j::Value(16)})}, {"preview", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("asset.scan").ok);

    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("form")}, {"camera_and_light", j::Value(false)}})).ok);
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("plain")}, {"from_sheet", j::Value("sprites/plain.png")}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.ok && ts.value.find("id") != nullptr ? ts.value.find("id")->as_string() : std::string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Ground")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const std::string lay_id = lay.ok ? lay.value.find("created")->as_string() : std::string();
    JAGE_CHECK(s.run("tile.rect", obj({{"layer", j::Value(lay_id)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(5)}, {"y1", j::Value(3)}, {"tile", j::Value(1)}})).ok);

    // 2. Open Tile Palette in 2D view and verify icon buttons, active highlight, plain readout, and Hierarchy-style layer row + double-click rename.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(3.0)}, {"y", j::Value(2.0)}, {"ortho_size", j::Value(1.5)}})).ok);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("tile_palette")}})).ok);
    JAGE_CHECK(app.frame(0.016f));

    const auto find_el = [&](std::string_view name) -> jage::ui::Element* {
        return app.main_window().doc ? app.main_window().doc->root().find(name) : nullptr;
    };
    jage::ui::Element* brush = find_el("tile-tool-brush");
    jage::ui::Element* ccw = find_el("tile-turn-ccw");
    jage::ui::Element* mx = find_el("tile-mirror-x");
    jage::ui::Element* readout = find_el("tile-turn-readout");
    jage::ui::Element* row0 = find_el("tile-layer-row-0");
    JAGE_CHECK(brush != nullptr && brush->has_class("jage-icon-btn") && brush->has_class("jage-seg--on") && brush->attribute("tooltip") == "Brush (B)");
    JAGE_CHECK(ccw != nullptr && ccw->has_class("jage-icon-btn") && ccw->attribute("icon") == "turn-left");
    JAGE_CHECK(mx != nullptr && mx->has_class("jage-icon-btn") && mx->attribute("icon") == "mirror-x");
    JAGE_CHECK(readout != nullptr && readout->text().empty());
    JAGE_CHECK(row0 != nullptr && row0->has_class("jage-row") && row0->has_class("jage-row--selected"));

    // Mirror X -> readout becomes "1 x 1, mirrored"; turn CCW -> "1 x 1, mirrored, turned 90°".
    if (mx != nullptr && mx->on_click) mx->on_click(*mx);
    JAGE_CHECK(app.frame(0.016f));
    readout = find_el("tile-turn-readout");
    JAGE_CHECK(readout != nullptr && readout->text() == "1 x 1, mirrored");
    if (jage::ui::Element* turn_l = find_el("tile-turn-ccw"); turn_l != nullptr && turn_l->on_click) turn_l->on_click(*turn_l);
    JAGE_CHECK(app.frame(0.016f));
    readout = find_el("tile-turn-readout");
    JAGE_CHECK(readout != nullptr && readout->text() == "1 x 1, mirrored, turned 90\xC2\xB0");

    // Double-click layer row to rename inline.
    row0 = find_el("tile-layer-row-0");
    if (row0 != nullptr && row0->on_click) {
        row0->on_click(*row0);
        row0->on_click(*row0);
    }
    JAGE_CHECK(app.frame(0.016f));
    jage::ui::Element* rename_field = find_el("tile-layer-rename");
    JAGE_CHECK(rename_field != nullptr && rename_field->on_confirm);
    if (rename_field != nullptr && rename_field->on_confirm) {
        rename_field->set_text("Terrain");
        rename_field->on_confirm(*rename_field);
    }
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.active()->doc->find(sc::LocalId::parse(lay_id))->name == "Terrain");

    // 3. Render the plain solid-colour 6x4 tiled area in Edit Mode (overlays off) and verify ZERO dark seam across tile boundaries.
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    const ed::CommandResult vr = s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(240)}, {"out", j::Value("plain_tiles.png")}}));
    if (vr.ok) {
        std::vector<std::uint8_t> bytes;
        a::Image img;
        JAGE_CHECK(p::read_file(p::join(root, "plain_tiles.png"), bytes) && a::decode_image_rgba8(bytes, img, error));
        const std::uint32_t w = img.width, h = img.height;
        JAGE_CHECK(w == 320 && h == 240 && img.pixels.size() == std::size_t{w} * h * 4);
        if (w == 320 && h == 240 && img.pixels.size() == std::size_t{w} * h * 4) {
            const std::uint32_t cx = w / 2, cy = h / 2;
            const std::size_t ref_off = (std::size_t{cy} * w + cx) * 4;
            const int r0 = img.pixels[ref_off + 0], g0 = img.pixels[ref_off + 1], b0 = img.pixels[ref_off + 2];
            int seam_diffs = 0;
            for (std::uint32_t x = w / 4; x < (w * 3) / 4; ++x) {
                const std::size_t off = (std::size_t{cy} * w + x) * 4;
                if (std::abs(int{img.pixels[off + 0]} - r0) > 2 || std::abs(int{img.pixels[off + 1]} - g0) > 2 || std::abs(int{img.pixels[off + 2]} - b0) > 2) ++seam_diffs;
            }
            for (std::uint32_t y = h / 4; y < (h * 3) / 4; ++y) {
                const std::size_t off = (std::size_t{y} * w + cx) * 4;
                if (std::abs(int{img.pixels[off + 0]} - r0) > 2 || std::abs(int{img.pixels[off + 1]} - g0) > 2 || std::abs(int{img.pixels[off + 2]} - b0) > 2) ++seam_diffs;
            }
            std::printf("    plain solid tile seam check: ref=(%d,%d,%d) seam_diffs=%d across %ux%u\n", r0, g0, b0, seam_diffs, w, h);
            JAGE_CHECK(r0 > 40 && g0 > 120 && b0 > 140 && seam_diffs == 0);
        }
    }
    s.shutdown();
}

// Finding 10: tile commands refuse an unknown tile id and a layer without a tile_set.
JAGE_TEST(tile_palette, unknown_tile_id_and_layer_without_set_are_refused) {
    const jage::test::TempDir dir("tp-unknown");
    const std::string proj = p::join(dir.path(), "Unk");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Unk", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 2, 1));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("small")}, {"from_sheet", j::Value("sprites/base.png")}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("L")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const std::string lid = lay.value.find("created")->as_string();
    // Tile 42 is not in the 2-tile set: every writing command must refuse and leave no chunk behind.
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(42)}})).ok);
    JAGE_CHECK(!s.run("tile.rect", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(1)}, {"y1", j::Value(1)}, {"tile", j::Value(42)}})).ok);
    JAGE_CHECK(!s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(2)}, {"y1", j::Value(0)}, {"tile", j::Value(42)}})).ok);
    JAGE_CHECK(!s.run("tile.fill", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(42)}})).ok);
    JAGE_CHECK(s.active()->doc->find(sc::LocalId::parse(lid))->children.empty());
    // A layer with no tile_set must also refuse tile.paint.
    const ed::CommandResult bare = s.run("entity.create", obj({{"name", j::Value("Bare")}}));
    const std::string bid = bare.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(bid)}, {"type", j::Value("TileLayer2D")}})).ok);
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(bid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    s.shutdown();
}

// Painting one cell into a legacy 256-char block preserves the other 255 cells' distinct symbols and migrates them to a tileset in one undo step.
JAGE_TEST(tile_palette, legacy_block_paint_preserves_other_255_cells_and_pick_sees_distinct_symbols) {
    const jage::test::TempDir dir("tp-legacy-paint");
    const std::string proj = p::join(dir.path(), "LegPaint");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "LegPaint", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/old.png", 3, 1));
    const a::AssetId sp0 = a::find_sprite(*s.assets(), "sprites/old.png#old_0");
    const a::AssetId sp1 = a::find_sprite(*s.assets(), "sprites/old.png#old_1");
    const a::AssetId sp2 = a::find_sprite(*s.assets(), "sprites/old.png#old_2");
    JAGE_CHECK(sp0.valid() && sp1.valid() && sp2.valid());

    // Build a pre-tileset layer with 3 distinct rules (#, ~, P) and a 256-char legacy TileChunk2D.
    const ed::CommandResult lay = s.run("entity.create", obj({{"name", j::Value("OldGround")}}));
    const std::string lid = lay.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(lid)}, {"type", j::Value("TileLayer2D")}})).ok);
    const auto add_rule = [&](const char* name, const char* sym, const a::AssetId& sp, bool solid) {
        const ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value(name)}, {"parent", j::Value(lid)}}));
        const std::string rid = r.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("symbol")}, {"value", j::Value(sym)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("sprite")}, {"value", j::Value(sp.str())}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("solid")}, {"value", j::Value(solid)}})).ok);
    };
    add_rule("Earth", "#", sp0, true);
    add_rule("Water", "~", sp1, false);
    add_rule("Crate", "P", sp2, true);
    const ed::CommandResult ch = s.run("entity.create", obj({{"name", j::Value("OldChunk")}, {"parent", j::Value(lid)}}));
    const std::string chid = ch.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(chid)}, {"type", j::Value("TileChunk2D")}})).ok);
    std::string legacy_cells(256, '.');
    legacy_cells[0] = '#';
    legacy_cells[1] = '~';
    legacy_cells[2] = 'P';
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(chid)}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("cells")}, {"value", j::Value(legacy_cells)}})).ok);

    // tile.pick sees three distinct ids before any write.
    const ed::CommandResult p0 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    const ed::CommandResult p1 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(1)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    const ed::CommandResult p2 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(2)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    JAGE_CHECK(p0.ok && p1.ok && p2.ok);
    const int id_earth = static_cast<int>(p0.value.find("tile")->as_int());
    const int id_water = static_cast<int>(p1.value.find("tile")->as_int());
    const int id_crate = static_cast<int>(p2.value.find("tile")->as_int());
    JAGE_CHECK(id_earth > 0 && id_water > 0 && id_crate > 0 && id_earth != id_water && id_earth != id_crate && id_water != id_crate);

    // Paint one new cell at (3, 0): all 3 prior cells retain their distinct tiles and sprites in the migrated tileset.
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(3)}, {"y", j::Value(0)}, {"tile", j::Value(id_earth)}})).ok);
    const ed::CommandResult a0 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    const ed::CommandResult a1 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(1)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    const ed::CommandResult a2 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(2)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    const ed::CommandResult a3 = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(3)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    JAGE_CHECK(a0.value.find("tile")->as_int() == id_earth && a1.value.find("tile")->as_int() == id_water &&
               a2.value.find("tile")->as_int() == id_crate && a3.value.find("tile")->as_int() == id_earth);
    const sc::Entity* lay_ent = s.active()->doc->find(sc::LocalId::parse(lid));
    const j::Value* ts_ref = lay_ent->components.at("TileLayer2D").find("tile_set");
    JAGE_CHECK(ts_ref != nullptr && !ts_ref->as_string().empty());
    const auto ts_data = ph::tileset_data(a::AssetId::parse(ts_ref->as_string()).value);
    JAGE_CHECK(ts_data != nullptr && ts_data->tiles.size() == 3);
    if (ts_data != nullptr) {
        const ph::TileDef* td_e = ts_data->find(static_cast<std::uint16_t>(id_earth));
        const ph::TileDef* td_w = ts_data->find(static_cast<std::uint16_t>(id_water));
        const ph::TileDef* td_c = ts_data->find(static_cast<std::uint16_t>(id_crate));
        JAGE_CHECK(td_e && td_e->sprite == sp0.value && td_e->solid);
        JAGE_CHECK(td_w && td_w->sprite == sp1.value && !td_w->solid);
        JAGE_CHECK(td_c && td_c->sprite == sp2.value && td_c->solid);
    }
    // One Undo takes back both the paint and the tileset creation.
    JAGE_CHECK(s.undo().ok);
    const sc::Entity* ch_after_undo = s.active()->doc->find(sc::LocalId::parse(chid));
    JAGE_CHECK(ch_after_undo->components.at("TileChunk2D").find("cells")->as_string() == legacy_cells);
    s.shutdown();
}

// Damaged blocks (wrong row count or short legacy cells) and duplicate chunks at one coordinate are refused without overwriting.
JAGE_TEST(tile_palette, damaged_and_duplicate_chunks_are_refused_without_overwriting) {
    const jage::test::TempDir dir("tp-damaged");
    const std::string proj = p::join(dir.path(), "Dmg");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Dmg", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 2, 1));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("s")}, {"from_sheet", j::Value("sprites/base.png")}}));
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("L")}, {"tileset", j::Value(ts_id)}}));
    const std::string lid = lay.value.find("created")->as_string();

    // Case 1: 15 rows instead of 16.
    const ed::CommandResult ch1 = s.run("entity.create", obj({{"name", j::Value("BadRows")}, {"parent", j::Value(lid)}}));
    const std::string ch1_id = ch1.value.find("created")->as_string();
    j::Array fifteen;
    for (int i = 0; i < 15; ++i) fifteen.emplace_back(". . . . . . . . . . . . . . . .");
    JAGE_CHECK(s.apply(sc::cmd_set_component(sc::LocalId::parse(ch1_id), "TileChunk2D", obj({{"$v", j::Value(2)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"cells", j::Value("")}, {"rows", j::Value(fifteen)}}))).ok);
    const std::string before1 = j::write(s.active()->doc->find(sc::LocalId::parse(ch1_id))->components.at("TileChunk2D"));
    const ed::CommandResult fail1 = s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}}));
    JAGE_CHECK(!fail1.ok && fail1.error.find("BadRows") != std::string::npos);
    JAGE_CHECK(j::write(s.active()->doc->find(sc::LocalId::parse(ch1_id))->components.at("TileChunk2D")) == before1);

    // Case 2: 255-char legacy cells string.
    JAGE_CHECK(s.apply(sc::cmd_set_component(sc::LocalId::parse(ch1_id), "TileChunk2D", obj({{"$v", j::Value(2)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"cells", j::Value(std::string(255, 'x'))}, {"rows", j::Value(j::Array{})}}))).ok);
    const std::string before2 = j::write(s.active()->doc->find(sc::LocalId::parse(ch1_id))->components.at("TileChunk2D"));
    const ed::CommandResult fail2 = s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}}));
    JAGE_CHECK(!fail2.ok && fail2.error.find("256") != std::string::npos);
    JAGE_CHECK(j::write(s.active()->doc->find(sc::LocalId::parse(ch1_id))->components.at("TileChunk2D")) == before2);

    // Case 3: duplicate TileChunk2D at (0, 0).
    j::Array sixteen;
    for (int i = 0; i < 16; ++i) sixteen.emplace_back(". . . . . . . . . . . . . . . .");
    JAGE_CHECK(s.apply(sc::cmd_set_component(sc::LocalId::parse(ch1_id), "TileChunk2D", obj({{"$v", j::Value(2)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"cells", j::Value("")}, {"rows", j::Value(sixteen)}}))).ok);
    const ed::CommandResult ch2 = s.run("entity.create", obj({{"name", j::Value("DupChunk")}, {"parent", j::Value(lid)}}));
    const std::string ch2_id = ch2.value.find("created")->as_string();
    JAGE_CHECK(s.apply(sc::cmd_set_component(sc::LocalId::parse(ch2_id), "TileChunk2D", obj({{"$v", j::Value(2)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"cells", j::Value("")}, {"rows", j::Value(sixteen)}}))).ok);
    const ed::CommandResult fail3 = s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}}));
    JAGE_CHECK(!fail3.ok && fail3.error.find("duplicate") != std::string::npos);
    s.shutdown();
}

// A large background fill cancels cleanly on a concurrent edit or scene switch and never writes into another scene.
JAGE_TEST(tile_palette, large_fill_cancels_on_concurrent_edit_or_scene_switch_and_uses_undo_mark) {
    const jage::test::TempDir dir("tp-fill-safe");
    const std::string proj = p::join(dir.path(), "FillSafe");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "FillSafe", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 3, 1));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("s")}, {"from_sheet", j::Value("sprites/base.png")}}));
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Big")}, {"tileset", j::Value(ts_id)}}));
    const std::string lid = lay.value.find("created")->as_string();
    // Create a second scene with an entity at the exact same local id as `lay` to catch cross-scene writes.
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}})).ok);
    const ed::CommandResult other_lay = s.run("tile.layer.new", obj({{"name", j::Value("OtherBig")}, {"tileset", j::Value(ts_id)}}));
    const std::string other_lid = other_lay.value.find("created")->as_string();
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);

    // 256 x 256 border (> 4,096 cells -> multi-slice async fill).
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(255)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(255)}, {"x1", j::Value(255)}, {"y1", j::Value(255)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(0)}, {"y1", j::Value(255)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(255)}, {"y0", j::Value(0)}, {"x1", j::Value(255)}, {"y1", j::Value(255)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(10.0)}, {"y", j::Value(10.0)}, {"ortho_size", j::Value(12.0)}})).ok);

    ed::TilePalette& tp = ed::tile_palette(s);
    tp.set_active_layer(sc::LocalId::parse(lid));
    tp.select_single_tile(2, 0);
    tp.set_tool(ed::TileTool::Fill, true);
    auto click_fill = [&] {
        jage::ui::PointerEventRef down{}; down.kind = "down"; down.button = 1; down.x = 400.0f; down.y = 300.0f;
        jage::ui::PointerEventRef up{}; up.kind = "up"; up.button = 1; up.x = 400.0f; up.y = 300.0f;
        JAGE_CHECK(tp.pointer(down, 400.0f, 300.0f, 800.0f, 600.0f));
        JAGE_CHECK(tp.pointer(up, 400.0f, 300.0f, 800.0f, 600.0f));
        JAGE_CHECK(tp.fill_pending());
    };

    auto wait_one_slice = [&] {
        const jage::test::HangDeadline wait(10.0);
        while (tp.fill_pending() && tp.status == "filling..." && wait.open()) {
            p::sleep_ns(1'000'000);
            tp.tick();
        }
    };

    // Case A: concurrent edit during multi-slice fill cancels fill and preserves the new edit.
    click_fill();
    wait_one_slice();  // slice 1 applies
    JAGE_CHECK(tp.fill_pending());
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(5)}, {"y", j::Value(5)}, {"tile", j::Value(3)}})).ok);
    tp.tick();
    JAGE_CHECK(!tp.fill_pending());
    const ed::CommandResult keep = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(5)}, {"y", j::Value(5)}, {"select", j::Value(false)}}));
    JAGE_CHECK(keep.ok && keep.value.find("tile")->as_int() == 3);
    const ed::CommandResult rolled = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(10)}, {"y", j::Value(10)}, {"select", j::Value(false)}}));
    JAGE_CHECK(rolled.ok && rolled.value.find("tile")->as_int() == 0);
    // Clear (5, 5) back to 0 for next cases.
    JAGE_CHECK(s.run("tile.erase", obj({{"layer", j::Value(lid)}, {"x", j::Value(5)}, {"y", j::Value(5)}})).ok);

    // Case B: switching scene tabs during fill never modifies the other scene.
    tp.select_single_tile(2, 0);
    click_fill();
    wait_one_slice();
    JAGE_CHECK(tp.fill_pending());
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("other")}})).ok);
    tp.tick();
    JAGE_CHECK(!tp.fill_pending());
    JAGE_CHECK(s.active()->doc->find(sc::LocalId::parse(other_lid))->children.empty());
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult undone_orig = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(10)}, {"y", j::Value(10)}, {"select", j::Value(false)}}));
    JAGE_CHECK(undone_orig.ok && undone_orig.value.find("tile")->as_int() == 0);

    // Case C (Finding 4): undo_mark stays accurate after undo history drops old steps.
    const ed::CommandResult dummy = s.run("entity.create", obj({{"name", j::Value("MarkTest")}}));
    const sc::LocalId dummy_id = sc::LocalId::parse(dummy.value.find("created")->as_string());
    for (int i = 0; i < 110; ++i) JAGE_CHECK(s.apply(sc::cmd_rename(dummy_id, "m" + std::to_string(i))).ok);
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(2)}, {"y", j::Value(2)}, {"tile", j::Value(3)}})).ok);
    s.undo_megabytes = 0;
    JAGE_CHECK(s.run("edit.undo_limit").ok && s.active()->undo->dropped() > 0);
    tp.set_active_layer(sc::LocalId::parse(lid));
    tp.select_single_tile(2, 0);
    click_fill();
    const jage::test::HangDeadline fill_wait(10.0);
    while (tp.fill_pending() && fill_wait.open()) {
        if (tp.status == "filling...") p::sleep_ns(1'000'000);
        tp.tick();
    }
    JAGE_CHECK(!tp.fill_pending());
    JAGE_CHECK(s.undo().ok);
    // One Undo reverted the fill AND left the pre-fill sentinel cell (2, 2) == 3 untouched.
    const ed::CommandResult after_u = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(2)}, {"y", j::Value(2)}, {"select", j::Value(false)}}));
    const ed::CommandResult fill_gone = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(10)}, {"y", j::Value(10)}, {"select", j::Value(false)}}));
    JAGE_CHECK(after_u.ok && after_u.value.find("tile")->as_int() == 3 && fill_gone.ok && fill_gone.value.find("tile")->as_int() == 0);
    s.shutdown();
}

// tile.set.new refuses overwrite without flag, drop_sheet picks a free name, and manifest stays sorted for asset.scan.
JAGE_TEST(tile_palette, set_overwrite_guard_drop_free_name_and_sorted_manifest) {
    const jage::test::TempDir dir("tp-overwrite");
    const std::string proj = p::join(dir.path(), "Ovr");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Ovr", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/ground.png", 2, 1));
    JAGE_CHECK(s.run("tile.set.new", obj({{"name", j::Value("ground")}, {"from_sheet", j::Value("sprites/ground.png")}})).ok);
    // May-follow #13: asset.scan after tile.set.new leaves assets.manifest.json byte-for-byte identical.
    std::string man_before, man_after;
    JAGE_CHECK(p::read_text(p::join(proj, "assets.manifest.json"), man_before));
    JAGE_CHECK(s.run("asset.scan").ok);
    JAGE_CHECK(p::read_text(p::join(proj, "assets.manifest.json"), man_after));
    JAGE_CHECK(man_before == man_after);

    std::string ts_before;
    JAGE_CHECK(p::read_text(p::join(proj, "assets/tilesets/ground.tileset.json"), ts_before));
    // Re-running tile.set.new with from_sheet or tiles without overwrite=true must fail and leave bytes unchanged.
    JAGE_CHECK(!s.run("tile.set.new", obj({{"name", j::Value("ground")}, {"from_sheet", j::Value("sprites/ground.png")}})).ok);
    j::Array custom;
    custom.push_back(obj({{"id", j::Value(1)}, {"name", j::Value("x")}, {"solid", j::Value(false)}}));
    JAGE_CHECK(!s.run("tile.set.new", obj({{"name", j::Value("ground")}, {"tiles", j::Value(custom)}})).ok);
    std::string ts_after;
    JAGE_CHECK(p::read_text(p::join(proj, "assets/tilesets/ground.tileset.json"), ts_after) && ts_after == ts_before);
    // Dropping the same sheet again creates a free sibling name (ground-2.tileset.json) and leaves ground.tileset.json untouched.
    ed::TilePalette& tp = ed::tile_palette(s);
    JAGE_CHECK(tp.drop_sheet("assets/sprites/ground.png", err));
    JAGE_CHECK(p::exists(p::join(proj, "assets/tilesets/ground-2.tileset.json")));
    JAGE_CHECK(p::read_text(p::join(proj, "assets/tilesets/ground.tileset.json"), ts_after) && ts_after == ts_before);
    s.shutdown();
}

// Save Stamp re-reads external disk edits, surfaces errors, and exposes tile.stamp.save on CLI and MCP.
JAGE_TEST(tile_palette, save_stamp_preserves_external_disk_edits_and_has_mcp_twin) {
    const jage::test::TempDir dir("tp-stamp-save");
    const std::string proj = p::join(dir.path(), "StSave");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "StSave", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 2, 1));
    JAGE_CHECK(s.run("tile.set.new", obj({{"name", j::Value("base")}, {"from_sheet", j::Value("sprites/base.png")}})).ok);
    const std::string ts_full = p::join(proj, "assets/tilesets/base.tileset.json");
    // Simulate an external edit on disk (adding tile #99) while editor holds the old copy in memory.
    std::string raw;
    JAGE_CHECK(p::read_text(ts_full, raw));
    ph::TileSetData ext;
    JAGE_CHECK(ph::parse_tileset(raw, ext, err));
    ph::TileDef extra;
    extra.id = 99;
    extra.name = "external_tile";
    extra.solid = true;
    extra.shape.kind = ph::TileShapeKind::Full;
    extra.shape.preset = "full";
    extra.order = 99;
    ext.tiles.push_back(extra);
    JAGE_CHECK(p::write_text(ts_full, ph::write_tileset_json(ext)));

    // Save Stamp through tile.stamp.save must preserve external tile #99 AND append the new stamp.
    ed::TilePalette& tp = ed::tile_palette(s);
    tp.select_single_tile(1, 0);
    JAGE_CHECK(tp.save_current_stamp("Corner", err));
    std::string merged;
    JAGE_CHECK(p::read_text(ts_full, merged));
    ph::TileSetData after;
    JAGE_CHECK(ph::parse_tileset(merged, after, err));
    JAGE_CHECK(after.find(99) != nullptr && after.stamps.size() == 1 && after.stamps[0].name == "Corner");
    // Explicit tile and turn parameters must be accepted by tile.stamp.save as declared command params.
    JAGE_CHECK(s.run("tile.stamp.save", obj({{"name", j::Value("Turned")}, {"tile", j::Value(1)}, {"turn", j::Value(3)}})).ok);
    JAGE_CHECK(p::read_text(ts_full, merged));
    ph::TileSetData after_turned;
    JAGE_CHECK(ph::parse_tileset(merged, after_turned, err));
    JAGE_CHECK(after_turned.stamps.size() == 2 && after_turned.stamps[1].name == "Turned" &&
               after_turned.stamps[1].cells.size() == 1 && after_turned.stamps[1].cells[0] == ph::pack_tile_cell(1, 3));

    // Broken disk file surfaces error in tp.status.
    JAGE_CHECK(p::write_text(ts_full, "{broken"));
    JAGE_CHECK(!tp.save_current_stamp("FailStamp", err) && !err.empty() && !tp.status.empty());
    s.shutdown();
}

// Cut/Paste and Pick preserve 100x20 regions without 64-cell truncation; stamp holes skip 0; hidden layers and >2M fills fail.
JAGE_TEST(tile_palette, cut_paste_pick_100x20_stamp_hole_hidden_layer_and_fill_limit) {
    const jage::test::TempDir dir("tp-cut-100");
    const std::string proj = p::join(dir.path(), "Cut100");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Cut100", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 3, 1));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("s")}, {"from_sheet", j::Value("sprites/base.png")}}));
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("L")}, {"tileset", j::Value(ts_id)}}));
    const std::string lid = lay.value.find("created")->as_string();

    // Paint corners across a 100 x 20 region (x=0..99, y=0..19).
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(99)}, {"y", j::Value(19)}, {"tile", j::Value(2)}})).ok);
    // tile.pick over 100 x 20 returns full 100 x 20 stamp (not truncated to 64).
    const ed::CommandResult pk = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(99)}, {"y1", j::Value(19)}, {"select", j::Value(false)}}));
    JAGE_CHECK(pk.ok && pk.value.find("stamp")->find("width")->as_int() == 100 && pk.value.find("stamp")->find("height")->as_int() == 20);

    // Cut 100 x 20 via Ctrl+X and Paste via Ctrl+V at (0, 30): far corner (99, 49) survives intact.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    ed::TilePalette& tp = ed::tile_palette(s);
    tp.set_active_layer(sc::LocalId::parse(lid));
    tp.set_tool(ed::TileTool::Select, true);
    tp.has_selection = true;
    tp.sel_x0 = 0; tp.sel_y0 = 0; tp.sel_x1 = 99; tp.sel_y1 = 19;
    JAGE_CHECK(tp.key(jage::platform::Key::X, false, true));
    JAGE_CHECK(tp.clip_w == 100 && tp.clip_h == 20);
    JAGE_CHECK(tp.key(jage::platform::Key::V, false, true));
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(30)}})).ok);
    const ed::CommandResult far_c = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(99)}, {"y", j::Value(49)}, {"select", j::Value(false)}}));
    JAGE_CHECK(far_c.ok && far_c.value.find("tile")->as_int() == 2);

    // Stamp with hole (0) leaves underlying ground intact (matches preview).
    JAGE_CHECK(s.run("tile.rect", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(1)}, {"y1", j::Value(1)}, {"tile", j::Value(1)}})).ok);
    j::Array hole_cells;
    hole_cells.push_back(j::Array{j::Value(2), j::Value(0)});
    hole_cells.push_back(j::Array{j::Value(0), j::Value(0)});
    hole_cells.push_back(j::Array{j::Value(2), j::Value(0)});
    hole_cells.push_back(j::Array{j::Value(2), j::Value(0)});
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"stamp", obj({{"width", j::Value(2)}, {"height", j::Value(2)}, {"cells", j::Value(hole_cells)}})}})).ok);
    const ed::CommandResult hole_p = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(1)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    JAGE_CHECK(hole_p.ok && hole_p.value.find("tile")->as_int() == 1);

    // Hidden and locked layers refuse painting, and unhiding/unlocking restores painting.
    JAGE_CHECK(s.run("view.hide", obj({{"id", j::Value(lid)}, {"on", j::Value(true)}})).ok);
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("view.hide", obj({{"id", j::Value(lid)}, {"on", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.lock", obj({{"id", j::Value(lid)}, {"on", j::Value(true)}})).ok);
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("view.lock", obj({{"id", j::Value(lid)}, {"on", j::Value(false)}})).ok);

    // Used area exceeding 2,000,000 cells refuses tile.fill with ok == false.
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(2000)}, {"y", j::Value(2000)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.fill", obj({{"layer", j::Value(lid)}, {"x", j::Value(10)}, {"y", j::Value(10)}, {"tile", j::Value(2)}})).ok);
    s.shutdown();
}

// Palette tracks active layer tileset across layers/Inspector/scenes, refuses mismatched strokes, attaches on bare layer, and reloads disk edits.
JAGE_TEST(tile_palette, palette_tracks_layer_tileset_blocks_mismatch_and_reloads_disk_edits) {
    const jage::test::TempDir dir("tp-sync-ts");
    const std::string proj = p::join(dir.path(), "SyncTs");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "SyncTs", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/set_a.png", 2, 1));
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/set_b.png", 2, 1));
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/set_c.png", 2, 1));

    const ed::CommandResult tsa = s.run("tile.set.new", obj({{"name", j::Value("set_a")}, {"from_sheet", j::Value("sprites/set_a.png")}}));
    const ed::CommandResult tsb = s.run("tile.set.new", obj({{"name", j::Value("set_b")}, {"from_sheet", j::Value("sprites/set_b.png")}}));
    JAGE_CHECK(tsa.ok && tsb.ok);
    const std::string id_a = tsa.value.find("id")->as_string();
    const std::string id_b = tsb.value.find("id")->as_string();
    const std::uint64_t num_a = a::AssetId::parse(id_a).value;
    const std::uint64_t num_b = a::AssetId::parse(id_b).value;

    // Unknown tileset text on tile.layer.new refuses; non-number tile refuses.
    JAGE_CHECK(!s.run("tile.layer.new", obj({{"name", j::Value("Bad")}, {"tileset", j::Value("no/such.tileset.json")}})).ok);

    const ed::CommandResult la = s.run("tile.layer.new", obj({{"name", j::Value("LayerA")}, {"tileset", j::Value(id_a)}}));
    const ed::CommandResult lb = s.run("tile.layer.new", obj({{"name", j::Value("LayerB")}, {"tileset", j::Value(id_b)}}));
    const ed::CommandResult bare = s.run("tile.layer.new", obj({{"name", j::Value("LayerBare")}, {"tileset", j::Value("")}}));
    JAGE_CHECK(la.ok && lb.ok && bare.ok);
    const sc::LocalId lid_a = sc::LocalId::parse(la.value.find("created")->as_string());
    const sc::LocalId lid_b = sc::LocalId::parse(lb.value.find("created")->as_string());
    const sc::LocalId lid_bare = sc::LocalId::parse(bare.value.find("created")->as_string());

    // Non-number tile argument or cell tile refuses instead of falling through to palette stamp.
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid_a.str())}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value("grass")}})).ok);
    j::Array bad_cells;
    bad_cells.push_back(j::Array{j::Value(0), j::Value(0), j::Value("grass")});
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid_a.str())}, {"cells", j::Value(bad_cells)}})).ok);

    ed::TilePalette& tp = ed::tile_palette(s);
    tp.set_active_layer(lid_a);
    JAGE_CHECK(tp.tileset_id == num_a);
    tp.set_active_layer(lid_b);
    JAGE_CHECK(tp.tileset_id == num_b);
    tp.set_active_layer(lid_a);
    JAGE_CHECK(tp.tileset_id == num_a);

    // Changing LayerA's tile_set via Inspector property.set updates palette on sync_active_layer.
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lid_a.str())}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("tile_set")}, {"value", j::Value(id_b)}})).ok);
    tp.sync_active_layer();
    JAGE_CHECK(tp.tileset_id == num_b);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lid_a.str())}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("tile_set")}, {"value", j::Value(id_a)}})).ok);
    tp.sync_active_layer();
    JAGE_CHECK(tp.tileset_id == num_a);

    // Dropping a new sheet switches palette to set_c while LayerA still uses set_a: painting into LayerA must refuse.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(2.0)}, {"y", j::Value(2.0)}, {"ortho_size", j::Value(6.0)}})).ok);
    JAGE_CHECK(tp.drop_sheet("assets/sprites/set_c.png", err));
    const std::uint64_t num_c = tp.tileset_id;
    JAGE_CHECK(num_c != 0 && num_c != num_a);
    tp.select_single_tile(1, 0);
    tp.set_tool(ed::TileTool::Brush, true);
    {
        jage::ui::PointerEventRef dn{}; dn.kind = "down"; dn.button = 1; dn.x = 400.0f; dn.y = 300.0f;
        jage::ui::PointerEventRef up{}; up.kind = "up"; up.button = 1; up.x = 400.0f; up.y = 300.0f;
        JAGE_CHECK(tp.pointer(dn, 400.0f, 300.0f, 800.0f, 600.0f));
        JAGE_CHECK(tp.pointer(up, 400.0f, 300.0f, 800.0f, 600.0f));
    }
    JAGE_CHECK(s.active()->doc->find(lid_a)->children.empty());
    JAGE_CHECK(tp.status.find("different tile set") != std::string::npos);

    // First interactive stroke on a layer without a tile_set attaches set_c and paints in one undo step.
    tp.set_active_layer(lid_bare);
    JAGE_CHECK(tp.tileset_id == num_c);
    {
        jage::ui::PointerEventRef dn{}; dn.kind = "down"; dn.button = 1; dn.x = 400.0f; dn.y = 300.0f;
        jage::ui::PointerEventRef up{}; up.kind = "up"; up.button = 1; up.x = 400.0f; up.y = 300.0f;
        JAGE_CHECK(tp.pointer(dn, 400.0f, 300.0f, 800.0f, 600.0f));
        JAGE_CHECK(tp.pointer(up, 400.0f, 300.0f, 800.0f, 600.0f));
    }
    JAGE_CHECK(tp.active_layer_tileset_id() == num_c && !s.active()->doc->find(lid_bare)->children.empty());
    JAGE_CHECK(s.undo().ok);
    JAGE_CHECK(tp.active_layer_tileset_id() == 0 && s.active()->doc->find(lid_bare)->children.empty());

    // Switching scene tab switches active layer and palette tileset to the other scene's layer.
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("second")}, {"camera_and_light", j::Value(false)}})).ok);
    const ed::CommandResult l2 = s.run("tile.layer.new", obj({{"name", j::Value("S2Layer")}, {"tileset", j::Value(id_b)}}));
    JAGE_CHECK(l2.ok);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    tp.sync_active_layer();
    JAGE_CHECK(tp.active_layer == lid_a && tp.tileset_id == num_a);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("second")}})).ok);
    tp.sync_active_layer();
    JAGE_CHECK(tp.active_layer == sc::LocalId::parse(l2.value.find("created")->as_string()) && tp.tileset_id == num_b);

    // External edit to set_b.tileset.json on disk reloads through the asset watcher without reopening.
    const std::string tsb_full = p::join(proj, "assets/tilesets/set_b.tileset.json");
    std::string raw;
    JAGE_CHECK(p::read_text(tsb_full, raw));
    ph::TileSetData mod;
    JAGE_CHECK(ph::parse_tileset(raw, mod, err));
    ph::TileDef extra;
    extra.id = 50;
    extra.name = "disk_reloaded";
    extra.solid = true;
    extra.shape.kind = ph::TileShapeKind::Full;
    extra.shape.preset = "full";
    extra.order = 50;
    mod.tiles.push_back(extra);
    const std::uint64_t rev_before = ph::tileset_revision();
    JAGE_CHECK(p::write_text(tsb_full, ph::write_tileset_json(mod)));
    JAGE_CHECK(s.run("asset.scan").ok);
    tp.tick();
    JAGE_CHECK(ph::tileset_revision() > rev_before);
    const auto reloaded = ph::tileset_data(num_b);
    JAGE_CHECK(reloaded && reloaded->find(50) != nullptr);
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(l2.value.find("created")->as_string())}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"tile", j::Value(50)}})).ok);
    s.shutdown();
}

// Every tile command enforces runtime cell bounds and 64-bit area limits without overflow or stalling.
JAGE_TEST(tile_palette, cell_coordinates_enforce_runtime_bounds_and_prevent_overflow) {
    const jage::test::TempDir dir("tp-bounds");
    const std::string proj = p::join(dir.path(), "Bounds");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Bounds", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/base.png", 2, 1));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("s")}, {"from_sheet", j::Value("sprites/base.png")}}));
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("L")}, {"tileset", j::Value(ts.value.find("id")->as_string())}}));
    const std::string lid = lay.value.find("created")->as_string();

    // Far/overflowing coordinates must fail immediately across all 7 coordinate-taking commands.
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(20'000'000)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(4294967296.0)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(1.5)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.rect", obj({{"layer", j::Value(lid)}, {"x0", j::Value(-2'000'000'000)}, {"y0", j::Value(0)}, {"x1", j::Value(2'000'000'000)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.rect", obj({{"layer", j::Value(lid)}, {"x0", j::Value(-2'000'000)}, {"y0", j::Value(0)}, {"x1", j::Value(2'000'000)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(0)}, {"y0", j::Value(0)}, {"x1", j::Value(2'000'000)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.line", obj({{"layer", j::Value(lid)}, {"x0", j::Value(-20'000'000)}, {"y0", j::Value(0)}, {"x1", j::Value(-19'999'990)}, {"y1", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.fill", obj({{"layer", j::Value(lid)}, {"x", j::Value(20'000'000)}, {"y", j::Value(0)}, {"tile", j::Value(1)}})).ok);
    JAGE_CHECK(!s.run("tile.erase", obj({{"layer", j::Value(lid)}, {"x0", j::Value(-2'000'000'000)}, {"y0", j::Value(0)}, {"x1", j::Value(2'000'000'000)}, {"y1", j::Value(0)}})).ok);
    JAGE_CHECK(!s.run("tile.erase", obj({{"layer", j::Value(lid)}, {"x", j::Value(20'000'000)}, {"y", j::Value(0)}})).ok);
    JAGE_CHECK(!s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(20'000'000)}, {"y", j::Value(0)}})).ok);
    JAGE_CHECK(!s.run("tile.move", obj({{"layer", j::Value(lid)}, {"x0", j::Value(16'000'000)}, {"y0", j::Value(0)}, {"x1", j::Value(16'000'005)}, {"y1", j::Value(0)}, {"dx", j::Value(100)}, {"dy", j::Value(0)}})).ok);
    JAGE_CHECK(s.active()->doc->find(sc::LocalId::parse(lid))->children.empty());
    s.shutdown();
}

// tile.set.new validates through parse_tileset (no crash on malformed shapes, no id truncation, rejects unknown sprites and >8191 sheet).
JAGE_TEST(tile_palette, tile_set_new_uses_shared_parser_and_rejects_malformed_shapes_and_oversized_sheets) {
    const jage::test::TempDir dir("tp-set-parse");
    const std::string proj = p::join(dir.path(), "SetParse");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "SetParse", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);

    // Malformed polygon points [1, 2, 3] must fail with exact parser message, never crash.
    j::Array bad_poly;
    bad_poly.push_back(obj({{"id", j::Value(1)}, {"shape", obj({{"points", j::Value(j::Array{j::Value(1), j::Value(2), j::Value(3)})}})}}));
    const ed::CommandResult r_poly = s.run("tile.set.new", obj({{"name", j::Value("bad_poly")}, {"tiles", j::Value(bad_poly)}}));
    JAGE_CHECK(!r_poly.ok && r_poly.error.find("shape polygon point needs [x, y]") != std::string::npos);

    // Empty shape object must fail.
    j::Array bad_empty;
    bad_empty.push_back(obj({{"id", j::Value(1)}, {"shape", obj({})}}));
    JAGE_CHECK(!s.run("tile.set.new", obj({{"name", j::Value("bad_empty")}, {"tiles", j::Value(bad_empty)}})).ok);

    // Out-of-range id 65537 must not wrap to 1.
    j::Array bad_id;
    bad_id.push_back(obj({{"id", j::Value(65537)}}));
    JAGE_CHECK(!s.run("tile.set.new", obj({{"name", j::Value("bad_id")}, {"tiles", j::Value(bad_id)}})).ok);

    // Unknown sprite must fail instead of silently clearing to 0.
    j::Array bad_sp;
    bad_sp.push_back(obj({{"id", j::Value(1)}, {"sprite", j::Value("no/such/sprite.png")}}));
    JAGE_CHECK(!s.run("tile.set.new", obj({{"name", j::Value("bad_sp")}, {"tiles", j::Value(bad_sp)}})).ok);

    // Oversized sheet (> 8,191 sprites) must refuse with clear error.
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/huge.png", 100, 82, 1));  // 8,200 sprites
    const ed::CommandResult r_huge = s.run("tile.set.new", obj({{"name", j::Value("huge")}, {"from_sheet", j::Value("sprites/huge.png")}}));
    JAGE_CHECK(!r_huge.ok && r_huge.error.find("8,191") != std::string::npos);
    s.shutdown();
}

// Tile Palette virtualizes 1,000 tiles (scroll, click #1000, paint), avoids hover rebuilds, survives set swap during drag, previews moved cells, and toggles eye/lock.
JAGE_TEST(tile_palette, panel_virtualizes_1000_tiles_avoids_hover_rebuild_holds_safe_set_and_previews_move) {
    const jage::test::TempDir dir("tp-panel-1k");
    const std::string proj = p::join(dir.path(), "Panel1K");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Panel1K", err));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(err) && app.open_project(proj, err));
    app.set_size(1280, 720);
    app.set_dpi(1.0f);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);

    j::Array tiles_1k;
    tiles_1k.reserve(1000);
    for (int i = 1; i <= 1000; ++i) {
        tiles_1k.push_back(obj({{"id", j::Value(i)}, {"name", j::Value("t" + std::to_string(i))}, {"solid", j::Value(true)}}));
    }
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("k1000")}, {"columns", j::Value(8)}, {"tiles", j::Value(tiles_1k)}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Main")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const std::string lid = lay.value.find("created")->as_string();

    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(5.0)}, {"y", j::Value(5.0)}, {"ortho_size", j::Value(8.0)}})).ok);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("tile_palette")}})).ok);
    JAGE_CHECK(app.frame(0.016f));

    auto find_el = [&](std::string_view name) -> jage::ui::Element* {
        return app.main_window().doc ? app.main_window().doc->root().find(name) : nullptr;
    };

    // Virtualized ListView holds all 125 rows (1,000 tiles) without instantiating all rows or capping at 256.
    jage::ui::Element* sheet = find_el("tile-palette-sheet");
    JAGE_CHECK(sheet != nullptr && sheet->item_count() == 125 && sheet->child_count() < 60);
    JAGE_CHECK(find_el("tile-cell-1000") == nullptr);
    if (sheet != nullptr) {
        sheet->scroll_to_index(124);
        JAGE_CHECK(app.main_window().doc->update());
    }
    jage::ui::Element* t1000 = find_el("tile-cell-1000");
    JAGE_CHECK(t1000 != nullptr && t1000->on_click);
    if (t1000 != nullptr && t1000->on_click) t1000->on_click(*t1000);
    JAGE_CHECK(app.frame(0.016f));

    ed::TilePalette& tp = ed::tile_palette(s);
    JAGE_CHECK(!tp.stamp_cells.empty() && ph::tile_cell_id(tp.stamp_cells[0]) == 1000);
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}})).ok);
    const ed::CommandResult pk = s.run("tile.pick", obj({{"layer", j::Value(lid)}, {"x", j::Value(0)}, {"y", j::Value(0)}, {"select", j::Value(false)}}));
    JAGE_CHECK(pk.ok && pk.value.find("tile")->as_int() == 1000);

    // Hovering across 50 cells updates the footer text without rebuilding the tile sheet element.
    tp.set_tool(ed::TileTool::Brush, true);
    JAGE_CHECK(app.frame(0.016f));
    const jage::ui::Element* sheet_before = find_el("tile-palette-sheet");
    JAGE_CHECK(sheet_before != nullptr);
    for (int i = 0; i < 50; ++i) {
        jage::ui::PointerEventRef mv{};
        mv.kind = "move";
        mv.x = 100.0f + static_cast<float>(i) * 12.0f;
        mv.y = 300.0f;
        JAGE_CHECK(tp.pointer(mv, mv.x, mv.y, 800.0f, 600.0f));
        JAGE_CHECK(app.frame(0.016f));
    }
    JAGE_CHECK(find_el("tile-palette-sheet") == sheet_before);

    // Replacing the tileset mid-sheet-drag keeps a live shared_ptr and never crashes.
    jage::ui::Element* c1 = find_el("tile-cell-1");
    jage::ui::Element* c2 = find_el("tile-cell-2");
    if (c1 == nullptr) {
        if (jage::ui::Element* sh = find_el("tile-palette-sheet")) { sh->scroll_to_index(0); (void)app.main_window().doc->update(); }
        c1 = find_el("tile-cell-1");
        c2 = find_el("tile-cell-2");
    }
    JAGE_CHECK(c1 != nullptr && c2 != nullptr && c1->on_pointer && c2->on_pointer);
    if (c1 != nullptr && c2 != nullptr) {
        const std::uint64_t tsid_num = a::AssetId::parse(ts_id).value;
        const auto orig_ts = ph::tileset_data(tsid_num);
        jage::ui::PointerEventRef dn{}; dn.kind = "down"; dn.button = 1;
        c1->on_pointer(*c1, dn);
        auto fresh = std::make_shared<ph::TileSetData>();
        fresh->name = "replaced";
        fresh->columns = 8;
        ph::TileDef td; td.id = 1; td.name = "a"; td.solid = true; fresh->tiles.push_back(td);
        ph::bind_tileset(tsid_num, fresh);
        jage::ui::PointerEventRef mv{}; mv.kind = "move"; mv.button = 1;
        jage::ui::PointerEventRef up{}; up.kind = "up"; up.button = 1;
        c2->on_pointer(*c2, mv);
        c2->on_pointer(*c2, up);
        JAGE_CHECK(tp.stamp_w == 2 && tp.stamp_h == 1);
        ph::bind_tileset(tsid_num, orig_ts);
    }

    // Move preview emits the actual source tile ids & turns (not hardcoded tile 1).
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(2)}, {"y", j::Value(2)}, {"tile", j::Value(7)}, {"turn", j::Value(3)}})).ok);
    JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lid)}, {"x", j::Value(4)}, {"y", j::Value(2)}, {"tile", j::Value(9)}, {"turn", j::Value(0)}})).ok);
    tp.set_tool(ed::TileTool::Move, true);
    tp.has_selection = true;
    tp.sel_x0 = 2; tp.sel_y0 = 2; tp.sel_x1 = 4; tp.sel_y1 = 2;
    {
        jage::ui::PointerEventRef dn{}; dn.kind = "down"; dn.button = 1; dn.x = 400.0f; dn.y = 300.0f;
        jage::ui::PointerEventRef mv{}; mv.kind = "move"; mv.button = 1; mv.x = 500.0f; mv.y = 250.0f;
        JAGE_CHECK(tp.pointer(dn, 400.0f, 300.0f, 800.0f, 600.0f));
        JAGE_CHECK(tp.pointer(mv, 500.0f, 250.0f, 800.0f, 600.0f));
        std::vector<ed::TilePalette::PreviewCell> prev;
        tp.collect_preview(prev);
        bool saw_7 = false, saw_9 = false;
        for (const auto& pc : prev) {
            if (ph::tile_cell_id(pc.packed) == 7 && ph::tile_cell_turn(pc.packed) == 3) saw_7 = true;
            if (ph::tile_cell_id(pc.packed) == 9 && ph::tile_cell_turn(pc.packed) == 0) saw_9 = true;
        }
        JAGE_CHECK(saw_7 && saw_9);
        jage::ui::PointerEventRef esc{}; esc.kind = "cancel";
        (void)tp.pointer(esc, 0.0f, 0.0f, 800.0f, 600.0f);
    }

    // Panel Eye and Lock buttons toggle both on and back off cleanly.
    JAGE_CHECK(app.frame(0.016f));
    const sc::LocalId lay_lid = sc::LocalId::parse(lid);
    if (jage::ui::Element* eye = find_el("tile-layer-eye-0"); eye && eye->on_click) eye->on_click(*eye);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ed::mark_of(s.edit_marks.hidden, *s.active()->doc, lay_lid) != ed::Mark::None);
    if (jage::ui::Element* eye = find_el("tile-layer-eye-0"); eye && eye->on_click) eye->on_click(*eye);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ed::mark_of(s.edit_marks.hidden, *s.active()->doc, lay_lid) == ed::Mark::None);

    if (jage::ui::Element* lock = find_el("tile-layer-lock-0"); lock && lock->on_click) lock->on_click(*lock);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ed::mark_of(s.edit_marks.locked, *s.active()->doc, lay_lid) != ed::Mark::None);
    if (jage::ui::Element* lock = find_el("tile-layer-lock-0"); lock && lock->on_click) lock->on_click(*lock);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ed::mark_of(s.edit_marks.locked, *s.active()->doc, lay_lid) == ed::Mark::None);
    s.shutdown();
}

// Single paint on a 1,024-chunk layer decodes only its touched chunk; 256 sprite thumbnails from one sheet decode PNG once.
JAGE_TEST(tile_palette, single_click_on_1024x256_layer_and_256_sprite_sheet_thumbnails_decode_once) {
    const jage::test::TempDir dir("tp-fast-click-thumb");
    const std::string proj = p::join(dir.path(), "FastClick");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "FastClick", err));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(proj)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/atlas256.png", 16, 16, 8));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("atlas256")}, {"from_sheet", j::Value("sprites/atlas256.png")}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.value.find("id")->as_string();
    const auto ts_data = ph::tileset_data(a::AssetId::parse(ts_id).value);
    JAGE_CHECK(ts_data && ts_data->tiles.size() == 256);

    // Resolve all 256 tile thumbnails through EditorImageProvider (sync): PNG sheet must be decoded exactly once.
    ed::EditorImageProvider provider(s, true);
    provider.set_sync_material_previews(true);
    const std::uint64_t decodes_before = ed::sprite_sheet_decode_count();
    for (const ph::TileDef& td : ts_data->tiles) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "sprite:%016llx", static_cast<unsigned long long>(td.sprite));
        jage::ui::TextureRef ref{};
        JAGE_CHECK(provider.resolve(buf, ref, nullptr) && ref.key != 0);
    }
    const std::uint64_t decodes_delta = ed::sprite_sheet_decode_count() - decodes_before;
    JAGE_CHECK(decodes_delta == 1);

    // Populate 1,024 chunks (1,024 x 256 cells) and measure a single-cell paint click.
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Big1024")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const sc::LocalId lay_lid = sc::LocalId::parse(lay.value.find("created")->as_string());
    j::Array row_arr;
    for (int r = 0; r < 16; ++r) row_arr.push_back(j::Value("1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"));
    std::vector<sc::Command> setup;
    std::uint32_t next_v = s.active()->doc->next_id().value;
    for (int cy = 0; cy < 16; ++cy) {
        for (int cx = 0; cx < 64; ++cx) {
            const sc::LocalId cid{next_v++};
            setup.push_back(sc::cmd_create("Ch_" + std::to_string(cx) + "_" + std::to_string(cy), lay_lid, 0xFFFFFFFFu, cid));
            setup.push_back(sc::cmd_set_component(cid, "TileChunk2D", obj({{"$v", j::Value(2)}, {"x", j::Value(cx)}, {"y", j::Value(cy)}, {"cells", j::Value("")}, {"rows", j::Value(row_arr)}})));
        }
    }
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(setup))).ok);
    int click_attempt = 0;
    double click_ms = 0.0;
    (void)jage::test::timing_bound("editor.tile_palette single click on 1,024-chunk layer", jage::test::Bound::Below, 25.0, "ms", [&]() -> double {
        const int tile_id = (click_attempt++ % 2 == 0) ? 2 : 1;
        const std::int64_t t0 = p::monotonic_ns();
        JAGE_CHECK(s.run("tile.paint", obj({{"layer", j::Value(lay_lid.str())}, {"x", j::Value(512)}, {"y", j::Value(128)}, {"tile", j::Value(tile_id)}})).ok);
        click_ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        return click_ms;
    });
    std::printf("    single click on 1,024x256 (1,024-chunk) layer: %.2f ms (256-thumb sheet decodes=%llu)\n", click_ms, static_cast<unsigned long long>(decodes_delta));
    s.shutdown();
}

// TileLayer2D Inspector labels the tileset entity reference "Rule Library" and hides it when tile_set is chosen and empty.
JAGE_TEST(tile_palette, tile_layer_inspector_hides_empty_rule_library_when_tile_set_chosen) {
    const jage::test::TempDir dir("tp-inspector-tileset-row");
    const std::string proj = p::join(dir.path(), "Insp");
    std::string err;
    JAGE_CHECK(sc::Project::create(proj, "Insp", err));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(err) && app.open_project(proj, err));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(create_sliced_sheet(s, proj, "sprites/sheet.png", 2, 1, 16));
    const ed::CommandResult ts = s.run("tile.set.new", obj({{"name", j::Value("sheet")}, {"from_sheet", j::Value("sprites/sheet.png")}}));
    JAGE_CHECK(ts.ok);
    const std::string ts_id = ts.value.find("id")->as_string();
    const ed::CommandResult lay = s.run("tile.layer.new", obj({{"name", j::Value("Ground")}, {"tileset", j::Value(ts_id)}}));
    JAGE_CHECK(lay.ok);
    const std::string lay_id = lay.value.find("created")->as_string();
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(lay_id)})}, {"primary", j::Value(lay_id)}})).ok);

    const auto has_label = [&](std::string_view want) {
        bool found = false;
        if (app.main_window().doc) {
            app.main_window().doc->root().visit([&](jage::ui::Element& e) {
                if (e.type() == "Label" && e.text() == want) found = true;
            });
        }
        return found;
    };

    // 1. Tile Set asset chosen, rule-library entity empty -> only "Tile Set" shown, "Rule Library" hidden.
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(has_label("Tile Set") && !has_label("Rule Library") && !has_label("Tileset"));

    // 2. Tile Set cleared -> both "Rule Library" and "Tile Set" shown.
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lay_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("tile_set")}, {"value", j::Value("")}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(has_label("Tile Set") && has_label("Rule Library"));

    // 3. Both Tile Set and rule-library entity filled -> both shown.
    const ed::CommandResult lib = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Rules")}}));
    JAGE_CHECK(lib.ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lay_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("tile_set")}, {"value", j::Value(ts_id)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(lay_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("tileset")}, {"value", j::Value(lib.value.find("created")->as_string())}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(lay_id)})}, {"primary", j::Value(lay_id)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(has_label("Tile Set") && has_label("Rule Library"));
    s.shutdown();
}

}  // namespace
