// 2D Scene view mode, project "view": "2d", Create > 2D group and image drops as sprites.
#include <algorithm>
#include <array>
#include <bit>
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
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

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

std::uint32_t float_bits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }

jage::ui::Element* find_el(ed::EditorApp& app, std::string_view name) {
    return app.main_window().doc != nullptr ? app.main_window().doc->root().find(name) : nullptr;
}

bool menu_has_2d_first(ed::Session& s) {
    const std::vector<jage::ui::MenuItem> items = ed::menu_items(s, ed::DockLayout{}, "Entity/Create", [](std::string_view, const j::Value&) {});
    for (const jage::ui::MenuItem& m : items) {
        if (m.name.starts_with("create-group-")) return m.name == "create-group-2D";
    }
    return false;
}

}  // namespace

// Event-driven walk: Start View 2d template -> flat Scene view -> drag image onto Scene -> sprite placed with no extra window.
JAGE_TEST(view_2d, template_2d_opens_flat_and_image_drop_becomes_sprite) {
    const jage::test::TempDir dir("editor-2d-walk", false);
    const std::string place = p::join(dir.path(), "Games");
    std::string before_state, before_prefs, error;
    const bool had_state = p::get_env("JAGE_EDITOR_STATE", before_state);
    const bool had_prefs = p::get_env("JAGE_EDITOR_PREFS", before_prefs);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    JAGE_CHECK(p::set_env("JAGE_EDITOR_PREFS", p::join(dir.path(), "editor-prefs.json")));
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        ed::EditorApp app(s, true);
        const bool up = app.init(error) && app.frame(0.016f);
        JAGE_CHECK(up);
        if (up) {
            const auto type = [&](std::string_view name, std::string_view text) {
                jage::ui::Element* e = find_el(app, name);
                JAGE_CHECK(e != nullptr && e->on_text_changed);
                if (e != nullptr && e->on_text_changed) { e->set_text(text); e->on_text_changed(*e); }
            };
            const auto click = [&](std::string_view name) {
                jage::ui::Element* e = find_el(app, name);
                JAGE_CHECK(e != nullptr && e->on_click);
                if (e != nullptr && e->on_click) e->on_click(*e);
                JAGE_CHECK(app.frame(0.016f));
            };
            type("start-folder", place);
            type("start-name", "FlatWalk");
            click("start-template-2d");
            click("start-create");
            for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
            JAGE_CHECK(s.has_project() && ed::project_view_is_2d(s));
            JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);
            JAGE_CHECK(s.tool == "rect");
            JAGE_CHECK(menu_has_2d_first(s));
            jage::ui::Element* btn_2d = find_el(app, "viewport-2d");
            JAGE_CHECK(btn_2d != nullptr && btn_2d->has_class("jage-seg--on"));
            // write a fresh image into assets/sprites, scan, and drop it into the flat Scene view
            const std::string img_rel = "sprites/drop_hero.png";
            JAGE_CHECK(p::write_file(p::join(s.project_folder(), "assets/" + img_rel), solid_png(32, 32, 80, 200, 120)));
            JAGE_CHECK(s.run("asset.scan").ok && app.frame(0.016f));
            jage::ui::Element* canvas = find_el(app, "viewport-canvas");
            JAGE_CHECK(canvas != nullptr && canvas->on_drag_over && canvas->on_drop);
            if (canvas != nullptr && canvas->on_drag_over && canvas->on_drop) {
                const std::size_t before_count = s.active()->doc->all().size();
                const jage::ui::Rect r = canvas->box().world;
                jage::ui::DragData drag;
                drag.type = "assets";
                drag.items = {img_rel};
                jage::ui::DragEvent ev{drag, r.x + r.width * 0.5f, r.y + r.height * 0.5f, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
                canvas->on_drag_over(*canvas, ev);
                JAGE_CHECK(ev.accepted && !ev.refused);
                canvas->on_drop(*canvas, ev);
                for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
                JAGE_CHECK(s.active()->doc->all().size() == before_count + 1);
                const sc::Entity* placed = s.active()->doc->find(s.primary());
                JAGE_CHECK(placed != nullptr && placed->name == "drop_hero" && placed->components.contains("SpriteRenderer"));
                JAGE_CHECK(app.windows().size() == 1);  // no extra window opened
                if (placed != nullptr && placed->components.contains("Transform")) {
                    const j::Value* pos = placed->components.at("Transform").find("position");
                    JAGE_CHECK(pos != nullptr && pos->type() == j::Type::Array && pos->as_array().size() == 3 && std::fabs(pos->as_array()[2].as_double()) < 1e-4);
                }
            }
        }
        s.shutdown();
    }
    JAGE_CHECK(had_state ? p::set_env("JAGE_EDITOR_STATE", before_state) : p::unset_env("JAGE_EDITOR_STATE"));
    JAGE_CHECK(had_prefs ? p::set_env("JAGE_EDITOR_PREFS", before_prefs) : p::unset_env("JAGE_EDITOR_PREFS"));
}

// 2D button on: right drag, middle drag, wheel-to-pointer, F and editor restart keep the view flat; pressed again restores 3D bit-for-bit.
JAGE_TEST(view_2d, toggle_keeps_view_flat_across_navigation_and_restart_and_restores_3d_to_the_bit) {
    const jage::test::TempDir dir("editor-2d-toggle", false);
    const std::string root = dir.child("proj");
    std::string before_prefs, error;
    const bool had_prefs = p::get_env("JAGE_EDITOR_PREFS", before_prefs);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_PREFS", p::join(dir.path(), "editor-prefs.json")));
    JAGE_CHECK(sc::Project::create(root, "Toggle2D", error));

    ed::Camera original;
    original.x = 3.125f; original.y = 4.375f; original.z = 9.25f;
    original.yaw = 0.4321f; original.pitch = -0.2718f;
    original.fov = 55.5f; original.focus = 7.75f;
    original.orthographic = false; original.ortho_size = 6.25f;
    const std::array<std::uint32_t, 8> want_bits = {
        float_bits(original.x), float_bits(original.y), float_bits(original.z),
        float_bits(original.yaw), float_bits(original.pitch), float_bits(original.fov),
        float_bits(original.focus), float_bits(original.ortho_size),
    };

    float flat_x = 0.0f, flat_y = 0.0f, flat_ortho = 0.0f;
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(root, error));
        for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
        s.camera = original;
        s.tool = "move";
        s.camera_moved();
        JAGE_CHECK(app.frame(0.016f));

        // press the 2D button
        jage::ui::Element* btn = find_el(app, "viewport-2d");
        JAGE_CHECK(btn != nullptr && btn->on_click);
        if (btn != nullptr && btn->on_click) btn->on_click(*btn);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f && s.tool == "rect");

        jage::ui::Element* canvas = find_el(app, "viewport-canvas");
        JAGE_CHECK(canvas != nullptr && canvas->on_pointer);
        if (canvas != nullptr && canvas->on_pointer) {
            const jage::ui::Rect r = canvas->box().world;
            const float cx = r.x + r.width * 0.5f, cy = r.y + r.height * 0.5f;
            // right drag pans in XY and never tilts or enters 3D fly
            const float x0 = s.camera.x, y0 = s.camera.y;
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", cx, cy, 2});
            JAGE_CHECK(!ed::scene_view(s).fly.active && ed::scene_view(s).pan_2d);
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", cx + 40.0f, cy - 20.0f, 2});
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", cx + 40.0f, cy - 20.0f, 2});
            JAGE_CHECK(s.camera.x < x0 && s.camera.y < y0 && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f && s.camera.mode_2d);

            // middle drag pans in XY and stays flat
            const float x1 = s.camera.x, y1 = s.camera.y;
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", cx, cy, 3});
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", cx - 30.0f, cy + 15.0f, 3});
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", cx - 30.0f, cy + 15.0f, 3});
            JAGE_CHECK(s.camera.x > x1 && s.camera.y > y1 && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f && s.camera.mode_2d);

            // wheel zooms toward the pointer: world point under off-center cursor stays pinned
            const float px = r.x + r.width * 0.75f, py = r.y + r.height * 0.25f;
            const float h = std::max(1.0f, r.height);
            const float scale_before = (2.0f * s.camera.ortho_size) / h;
            const float wx_before = s.camera.x + ((px - r.x) - r.width * 0.5f) * scale_before;
            const float wy_before = s.camera.y + (h * 0.5f - (py - r.y)) * scale_before;
            const float ortho_before = s.camera.ortho_size;
            canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"wheel", px, py, 0, 0, 120.0f, false, false, false, 0});
            const float scale_after = (2.0f * s.camera.ortho_size) / h;
            const float wx_after = s.camera.x + ((px - r.x) - r.width * 0.5f) * scale_after;
            const float wy_after = s.camera.y + (h * 0.5f - (py - r.y)) * scale_after;
            JAGE_CHECK(s.camera.ortho_size < ortho_before);
            JAGE_CHECK(std::fabs(wx_after - wx_before) < 1e-4f && std::fabs(wy_after - wy_before) < 1e-4f);
            JAGE_CHECK(s.camera.yaw == 0.0f && s.camera.pitch == 0.0f && s.camera.mode_2d);
        }

        // F (view.focus) and flat view.fly keep the view flat; view.orbit and tilted view.fly are refused
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sprite")}, {"position", j::Value(j::Array{j::Value(4.0), j::Value(-2.0), j::Value(0.0)})}})).ok);
        JAGE_CHECK(s.run("view.focus").ok);
        JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);
        JAGE_CHECK(!s.run("view.orbit", obj({{"yaw", j::Value(0.5)}, {"pitch", j::Value(0.3)}})).ok);
        JAGE_CHECK(!s.run("view.fly", obj({{"yaw", j::Value(0.5)}, {"pitch", j::Value(0.3)}, {"forward", j::Value(3.0)}})).ok);
        JAGE_CHECK(s.run("view.fly", obj({{"forward", j::Value(3.0)}})).ok);
        JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);

        flat_x = s.camera.x;
        flat_y = s.camera.y;
        flat_ortho = s.camera.ortho_size;
        JAGE_CHECK(s.save_preferences(error));
        s.shutdown();
    }

    // restart the editor: still flat; press 2D again -> exact bit-identical 3D view and tool restored
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);
        JAGE_CHECK(std::fabs(s.camera.x - flat_x) < 1e-4f && std::fabs(s.camera.y - flat_y) < 1e-4f && std::fabs(s.camera.ortho_size - flat_ortho) < 1e-4f);

        const ed::CommandResult off = s.run("view.2d", obj({{"toggle", j::Value(true)}}));
        JAGE_CHECK(off.ok && !s.camera.mode_2d && !s.camera.orthographic && s.tool == "move");
        const std::array<std::uint32_t, 8> got_bits = {
            float_bits(s.camera.x), float_bits(s.camera.y), float_bits(s.camera.z),
            float_bits(s.camera.yaw), float_bits(s.camera.pitch), float_bits(s.camera.fov),
            float_bits(s.camera.focus), float_bits(s.camera.ortho_size),
        };
        JAGE_CHECK(got_bits == want_bits);
        s.shutdown();
    }
    JAGE_CHECK(had_prefs ? p::set_env("JAGE_EDITOR_PREFS", before_prefs) : p::unset_env("JAGE_EDITOR_PREFS"));
}

// Project "view": "2d", new scene with 2D camera, every one of the 14 Create > 2D kinds plays 60 ticks without error and undoes cleanly.
JAGE_TEST(view_2d, project_setting_and_all_fourteen_create_2d_kinds_play_and_undo) {
    const jage::test::TempDir dir("editor-2d-create", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Create2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(!ed::project_view_is_2d(s) && !menu_has_2d_first(s));

    // set project view to 2d via project.set
    const ed::CommandResult set = s.run("project.set", obj({{"field", j::Value("view")}, {"value", j::Value("2d")}}));
    JAGE_CHECK(set.ok && set.value.find("view") != nullptr && set.value.find("view")->as_string() == "2d");
    JAGE_CHECK(ed::project_view_is_2d(s) && menu_has_2d_first(s));
    JAGE_CHECK(s.project()->unknown_keys().empty());

    // new scene opens flat and holds a 2D camera (Camera + Camera2D, orthographic, no Sun)
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("level1")}})).ok);
    JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f && s.tool == "rect");
    JAGE_CHECK(s.active()->doc->all().size() == 1);
    const sc::Entity* cam = s.active()->doc->find(s.active()->doc->all().front());
    JAGE_CHECK(cam != nullptr && cam->components.contains("Camera") && cam->components.contains("Camera2D") && !cam->components.contains("Light"));
    if (cam != nullptr && cam->components.contains("Camera")) {
        const j::Value* ortho = cam->components.at("Camera").find("orthographic");
        JAGE_CHECK(ortho != nullptr && ortho->as_bool());
    }

    // create all 14 kinds in an empty scene, play 60 ticks with zero Error diagnostics, and undo each cleanly
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("empty2d")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.active()->doc->all().empty());
    static constexpr const char* kAll2D[] = {
        "sprite", "tile-layer", "point-light-2d", "spot-light-2d", "directional-light-2d",
        "shadow-outline", "camera-2d", "parallax-layer", "sprite-mask", "sorting-group",
        "box-body-2d", "circle-body-2d", "capsule-body-2d", "character-2d",
    };
    const std::size_t undo_before = s.active()->undo->undo_count();
    for (const char* kind : kAll2D) {
        const ed::CommandResult r = s.run("object.create", obj({{"kind", j::Value(kind)}}));
        if (!r.ok) std::printf("    object.create %s failed: %s\n", kind, r.error.c_str());
        JAGE_CHECK(r.ok);
    }
    JAGE_CHECK(s.active()->doc->all().size() == std::size(kAll2D));
    JAGE_CHECK(s.active()->undo->undo_count() == undo_before + std::size(kAll2D));

    s.clear_console();
    const ed::CommandResult started = s.run("play.start");
    if (!started.ok) std::printf("    play.start failed: %s\n", started.error.c_str());
    JAGE_CHECK(started.ok && s.playing());
    if (s.playing()) {
        for (int i = 0; i < 60; ++i) JAGE_CHECK(s.run("play.step").ok);
        JAGE_CHECK(s.run("play.stop").ok);
    }
    int errors = 0;
    for (const ed::ConsoleEntry& e : s.console()) {
        if (e.severity == jage::core::Severity::Error) {
            ++errors;
            std::printf("    play error: [%s] %s\n", e.subsystem.c_str(), e.message.c_str());
        }
    }
    JAGE_CHECK(errors == 0);

    for (std::size_t i = 0; i < std::size(kAll2D); ++i) JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(s.active()->doc->all().empty());
    s.shutdown();
}

// 20 images dropped at once switch from none to single with console notices, place 20 sprites, and undo in one step.
JAGE_TEST(view_2d, twenty_dropped_images_become_sprites_in_one_undo_step) {
    const jage::test::TempDir dir("editor-2d-twenty", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Twenty2D", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/pics")));
    std::vector<std::string> paths;
    for (int i = 0; i < 20; ++i) {
        const std::string rel = "pics/img_" + std::to_string(i) + ".png";
        JAGE_CHECK(p::write_file(p::join(root, "assets/" + rel), solid_png(16, 16, static_cast<std::uint8_t>(20 + i * 10), 140, 200)));
        paths.push_back(rel);
    }

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("asset.scan").ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    s.clear_console();

    // verify none are sprites before the drop
    for (const std::string& rel : paths) {
        const auto rec = s.assets()->find_path(rel);
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) {
            const auto manifest = s.assets()->manifest_snapshot();
            JAGE_CHECK(ed::becomes_sprite(*rec, manifest.get()));
        }
    }

    const std::size_t entities_before = s.active()->doc->all().size();
    const std::size_t undo_before = s.active()->undo->undo_count();
    jage::ui::DragData drag;
    drag.type = "assets";
    drag.items = paths;
    const ed::Placeables found = ed::placeables(s, drag, true);
    JAGE_CHECK(found.images.size() == 20 && found.models.empty() && found.prefabs.empty());

    ed::SceneDrop drop;
    jage::ui::DragEvent ev{drag, 320.0f, 180.0f, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    const jage::ui::Rect view_rect{0.0f, 0.0f, 640.0f, 360.0f};
    drop.over(s, view_rect, ev);
    JAGE_CHECK(ev.accepted && !ev.refused);
    drop.drop(s, view_rect, ev);

    JAGE_CHECK(s.active()->doc->all().size() == entities_before + 20);
    JAGE_CHECK(s.active()->undo->undo_count() == undo_before + 1);
    int notices = 0;
    for (const ed::ConsoleEntry& c : s.console()) {
        if (c.message.find("is a sprite now") != std::string::npos) {
            ++notices;
            JAGE_CHECK(c.message.find("together with the new objects.") != std::string::npos);
        }
    }
    JAGE_CHECK(notices == 20);
    for (const std::string& rel : paths) {
        const auto rec = s.assets()->find_path(rel);
        const auto manifest = s.assets()->manifest_snapshot();
        const a::ManifestEntry* me = rec != nullptr && manifest != nullptr ? manifest->find(rec->id) : nullptr;
        JAGE_CHECK(me != nullptr && a::sprite_mode_of(&me->settings) == a::SpriteMode::Single);
    }

    // one undo reverts all 20 sprites AND all 20 sprite_mode settings
    JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(s.active()->doc->all().size() == entities_before);
    JAGE_CHECK(s.active()->undo->undo_count() == undo_before);
    for (const std::string& rel : paths) {
        const auto rec = s.assets()->find_path(rel);
        const auto manifest = s.assets()->manifest_snapshot();
        const a::ManifestEntry* me = rec != nullptr && manifest != nullptr ? manifest->find(rec->id) : nullptr;
        JAGE_CHECK(me != nullptr && a::sprite_mode_of(&me->settings) == a::SpriteMode::None);
    }

    // Dropping two images of different widths places their centres half-width + half-width + 0.25 m apart with no overlap.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(p::write_file(p::join(root, "assets/pics/narrow.png"), solid_png(100, 100, 200, 60, 60)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/pics/wide.png"), solid_png(400, 100, 60, 60, 200)));
    JAGE_CHECK(s.run("asset.scan").ok);
    jage::ui::DragData diff_drag;
    diff_drag.type = "assets";
    diff_drag.items = {"pics/narrow.png", "pics/wide.png"};
    jage::ui::DragEvent ev_diff{diff_drag, 320.0f, 180.0f, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    drop.over(s, view_rect, ev_diff);
    JAGE_CHECK(ev_diff.accepted);
    drop.drop(s, view_rect, ev_diff);
    const sc::Entity* narrow_e = nullptr;
    const sc::Entity* wide_e = nullptr;
    for (const sc::LocalId eid : s.active()->doc->all()) {
        const sc::Entity* e = s.active()->doc->find(eid);
        if (e != nullptr && e->name == "narrow") narrow_e = e;
        if (e != nullptr && e->name == "wide") wide_e = e;
    }
    JAGE_CHECK(narrow_e != nullptr && wide_e != nullptr);
    if (narrow_e != nullptr && wide_e != nullptr) {
        const double nx = narrow_e->components.at("Transform").find("position")->as_array()[0].as_double();
        const double wx = wide_e->components.at("Transform").find("position")->as_array()[0].as_double();
        // narrow is 1.0 m wide (half 0.5), wide is 4.0 m wide (half 2.0): centre distance must be 2.75 m.
        JAGE_CHECK(std::fabs((wx - nx) - 2.75) < 1e-3);
    }

    // 3D Scene view rejects image drops while 2D is off
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(false)}})).ok);
    jage::ui::DragEvent ev3d{drag, 320.0f, 180.0f, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    drop.over(s, view_rect, ev3d);
    JAGE_CHECK(!ev3d.accepted);
    s.shutdown();
}

// Flat 2D Scene view cannot be tilted or switched to perspective by axis, orbit, projection, camera or align commands.
JAGE_TEST(view_2d, flat_view_cannot_be_tilted_or_left_for_perspective) {
    const jage::test::TempDir dir("editor-2d-flat-lock", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Flat2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);

    const auto check_refused = [&](const ed::CommandResult& r, const char* label) {
        if (r.ok) std::printf("    %s unexpectedly succeeded in 2D\n", label);
        JAGE_CHECK(!r.ok && r.error.find("view.2d") != std::string::npos);
        JAGE_CHECK(s.camera.mode_2d && s.camera.orthographic && s.camera.yaw == 0.0f && s.camera.pitch == 0.0f);
    };
    check_refused(s.run("view.top"), "view.top");
    check_refused(s.run("view.front"), "view.front");
    check_refused(s.run("view.axis", obj({{"axis", j::Value("right")}})), "view.axis");
    check_refused(s.run("view.orbit", obj({{"yaw", j::Value(0.4)}, {"pitch", j::Value(-0.3)}})), "view.orbit");
    check_refused(s.run("view.projection", obj({{"toggle", j::Value(true)}})), "view.projection");
    check_refused(s.run("view.camera", obj({{"pitch", j::Value(-0.5)}})), "view.camera pitch");
    check_refused(s.run("view.camera", obj({{"yaw", j::Value(0.5)}})), "view.camera yaw");
    check_refused(s.run("view.camera", obj({{"orthographic", j::Value(false)}})), "view.camera perspective");

    // Plain XY pan / ortho_size in view.camera still succeeds in 2D.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(3.0)}, {"y", j::Value(-2.0)}, {"ortho_size", j::Value(6.0)}})).ok);
    JAGE_CHECK(s.camera.mode_2d && s.camera.x == 3.0f && s.camera.y == -2.0f && s.camera.ortho_size == 6.0f);

    // Aligning view to a tilted 3D object never leaves mode_2d active with a tilted camera.
    const ed::CommandResult tilted = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Tilted")}}));
    JAGE_CHECK(tilted.ok);
    const std::string tid = tilted.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tid)}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")},
        {"value", j::Value(j::Array{j::Value(0.25), j::Value(0.3), j::Value(0.0), j::Value(0.9206)})}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(tid)})}})).ok);
    (void)s.run("view.to_selection");
    JAGE_CHECK(!s.camera.mode_2d || (std::fabs(s.camera.yaw) < 1e-4f && std::fabs(s.camera.pitch) < 1e-4f));
    s.shutdown();
}

// Handles stay in XY in 2D mode, 3D stays unchanged when 2D is off, and CLI + MCP twins work.
JAGE_TEST(view_2d, xy_handles_and_cli_mcp_twins) {
    const jage::test::TempDir dir("editor-2d-handles", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Handles2D", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sprite")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}})).ok);

    // rect frame in 2D is XY
    const ed::GizmoFrame rf = ed::gizmo_frame(s, 800, 600);
    JAGE_CHECK(rf.valid && rf.n == 2 && rf.u == 0 && rf.v == 1);

    // move tool in 2D picks X and Y, never Z/XZ/YZ
    JAGE_CHECK(s.run("tool.move").ok);
    const ed::GizmoFrame mf = ed::gizmo_frame(s, 800, 600);
    float sx = 0, sy = 0, d = 0;
    const float x_tip[3] = {mf.origin[0] + mf.size * 0.8f, mf.origin[1], mf.origin[2]};
    const float y_tip[3] = {mf.origin[0], mf.origin[1] + mf.size * 0.8f, mf.origin[2]};
    JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, x_tip, sx, sy, d));
    JAGE_CHECK(ed::gizmo_pick(s, mf, 800, 600, sx, sy) == ed::GizmoHandle::MoveX);
    JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, y_tip, sx, sy, d));
    JAGE_CHECK(ed::gizmo_pick(s, mf, 800, 600, sx, sy) == ed::GizmoHandle::MoveY);

    // rotate tool in 2D exposes only RotateZ (no RotateFree in center)
    JAGE_CHECK(s.run("tool.rotate").ok);
    const ed::GizmoFrame rotf = ed::gizmo_frame(s, 800, 600);
    JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, rotf.origin, sx, sy, d));
    JAGE_CHECK(ed::gizmo_pick(s, rotf, 800, 600, sx, sy) == ed::GizmoHandle::None);
    const float z_ring[3] = {rotf.origin[0] + rotf.size, rotf.origin[1], rotf.origin[2]};
    JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, z_ring, sx, sy, d));
    JAGE_CHECK(ed::gizmo_pick(s, rotf, 800, 600, sx, sy) == ed::GizmoHandle::RotateZ);

    // MCP twin for view.2d, project.set view, and object.create
    ed::McpServer mcp(s);
    const std::string mcp_2d = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"view.2d","arguments":{"on":false}}})");
    JAGE_CHECK(mcp_2d.find("\"isError\":true") == std::string::npos && !s.camera.mode_2d);
    const std::string mcp_set = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"project.set","arguments":{"field":"view","value":"2d"}}})");
    JAGE_CHECK(mcp_set.find("\"isError\":true") == std::string::npos && ed::project_view_is_2d(s));

    // CLI twin for view.2d and project.settings
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "view.2d", "--project", root, "--scene", "main", "on=true"}, res, 0));
    JAGE_CHECK(res.stdout_text.find("\"mode_2d\": true") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "project.settings", "--project", root}, res, 0));
    JAGE_CHECK(res.stdout_text.find("\"view\": \"2d\"") != std::string::npos);
    s.shutdown();
}
