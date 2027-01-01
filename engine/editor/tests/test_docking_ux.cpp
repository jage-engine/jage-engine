// Docking UX tests: live tab drop preview, persistent floating windows, maximise, named layouts, and optional Retina stills.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> kv) {
    j::Object o;
    for (const auto& [k, v] : kv) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

struct ScopedEnv {
    std::string key, old;
    bool had = false;
    ScopedEnv(std::string k, const std::string& val) : key(std::move(k)) {
        had = p::get_env(key, old);
        (void)p::set_env(key, val);
    }
    ~ScopedEnv() {
        if (had) (void)p::set_env(key, old);
        else (void)p::unset_env(key);
    }
};

void send_mouse(ed::EditorApp& app, p::EventType type, float x, float y) {
    p::Event e;
    e.type = type;
    e.button = p::MouseButton::Left;
    e.x = x;
    e.y = y;
    app.handle_event(e);
}

void save_still_png(const std::string& path, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba) {
    jage::assets::Image img;
    img.width = w;
    img.height = h;
    img.pixels = rgba;
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    if (!png.empty()) {
        (void)p::create_directories(std::string(p::parent_path(path)));
        (void)p::write_file(path, png);
    }
}

jage::ui::Rect rect_of(ed::EditorApp& app, const std::string& name) {
    jage::ui::Element* e = app.main_window().doc->root().find(name);
    return e != nullptr ? e->box().world : jage::ui::Rect{};
}

// Drag a docked tab from its center to (tx, ty) without releasing, verifying the live preview.
bool drag_tab_hover(ed::EditorApp& app, const std::string& tab_panel, float tx, float ty) {
    const jage::ui::Rect tr = rect_of(app, "tab-" + tab_panel);
    if (tr.width <= 0 || tr.height <= 0) return false;
    const float sx = tr.x + tr.width * 0.5f;
    const float sy = tr.y + tr.height * 0.5f;
    send_mouse(app, p::EventType::MouseDown, sx, sy);
    send_mouse(app, p::EventType::MouseMove, sx + 12.0f, sy + 12.0f);
    send_mouse(app, p::EventType::MouseMove, tx, ty);
    return true;
}

}  // namespace

// Dragging a tab shows live drop preview for all six zones (left, right, top, bottom, tab, float) and commits on drop.
JAGE_TEST(docking, tab_drag_preview_and_drop_into_every_zone) {
    const jage::test::TempDir temp("dock-zones");
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", p::join(temp.path(), "editor-layouts.json"));
    const std::string proj = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj, "DockZones", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1200, 800);
    JAGE_CHECK(app.open_project(proj, error) && app.frame(0.016f));

    auto vp_group_rect = [&]() {
        jage::ui::Element* panel = app.main_window().doc->root().find("panel-viewport");
        return panel != nullptr && panel->parent() != nullptr ? panel->parent()->box().world : jage::ui::Rect{};
    };

    // Escape cancels an active drag cleanly without changing the layout.
    const std::string before_cancel = app.layout().text();
    const jage::ui::Rect vr0 = vp_group_rect();
    JAGE_CHECK(drag_tab_hover(app, "hierarchy", vr0.x + vr0.width * 0.08f, vr0.y + vr0.height * 0.5f));
    JAGE_CHECK(app.drag_preview().kind == ed::DockDropKind::Left);
    JAGE_CHECK(app.main_window().doc->root().find("dock-drop-preview") != nullptr);
    p::Event esc;
    esc.type = p::EventType::KeyDown;
    esc.key = p::Key::Escape;
    app.handle_event(esc);
    JAGE_CHECK(app.drag_preview().kind == ed::DockDropKind::None);
    JAGE_CHECK(app.main_window().doc->root().find("dock-drop-preview") == nullptr);
    send_mouse(app, p::EventType::MouseUp, vr0.x + vr0.width * 0.08f, vr0.y + vr0.height * 0.5f);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(app.layout().text() == before_cancel);

    // Test dropping hierarchy into Left, Right, Top, Bottom, and Center (Tab) of viewport.
    struct ZoneCase {
        const char* label;
        ed::DockDropKind kind;
        float rx, ry;
    };
    const ZoneCase cases[] = {
        {"Dock Left", ed::DockDropKind::Left, 0.08f, 0.50f},
        {"Dock Right", ed::DockDropKind::Right, 0.92f, 0.50f},
        {"Dock Top", ed::DockDropKind::Top, 0.50f, 0.08f},
        {"Dock Bottom", ed::DockDropKind::Bottom, 0.50f, 0.92f},
        {"Dock as Tab", ed::DockDropKind::Tab, 0.50f, 0.50f},
    };
    for (const ZoneCase& c : cases) {
        JAGE_CHECK(s.run("layout.reset").ok && app.frame(0.016f));
        const jage::ui::Rect vr = vp_group_rect();
        const float tx = vr.x + vr.width * c.rx;
        const float ty = vr.y + vr.height * c.ry;
        JAGE_CHECK(drag_tab_hover(app, "inspector", tx, ty));
        JAGE_CHECK(app.drag_preview().kind == c.kind && app.drag_preview().target_panel == "viewport");
        jage::ui::Element* lbl = app.main_window().doc->root().find("dock-drop-preview-label");
        JAGE_CHECK(lbl != nullptr && lbl->text() == c.label);
        send_mouse(app, p::EventType::MouseUp, tx, ty);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(app.main_window().doc->root().find("dock-drop-preview") == nullptr);
        ed::DockNode* vp_parent = nullptr;
        ed::DockNode* vp_node = app.layout().find_panel("viewport", &vp_parent);
        ed::DockNode* ins_node = app.layout().find_panel("inspector");
        JAGE_CHECK(vp_node != nullptr && ins_node != nullptr);
        if (c.kind == ed::DockDropKind::Tab) {
            JAGE_CHECK(vp_node == ins_node);
        } else {
            JAGE_CHECK(vp_parent != nullptr && vp_node != ins_node);
            const ed::DockSplit want_split = (c.kind == ed::DockDropKind::Left || c.kind == ed::DockDropKind::Right)
                ? ed::DockSplit::Horizontal : ed::DockSplit::Vertical;
            JAGE_CHECK(vp_parent->split == want_split);
            const bool want_first = (c.kind == ed::DockDropKind::Left || c.kind == ed::DockDropKind::Top);
            ed::DockNode* expected_ins = want_first ? vp_parent->first.get() : vp_parent->second.get();
            JAGE_CHECK(expected_ins == ins_node);
        }
    }

    // Dragging a tab outside dock-root shows the Floating preview and detaches it into a floating window on drop.
    JAGE_CHECK(s.run("layout.reset").ok && app.frame(0.016f));
    JAGE_CHECK(drag_tab_hover(app, "inspector", 600.0f, 10.0f));
    JAGE_CHECK(app.drag_preview().kind == ed::DockDropKind::Floating);
    jage::ui::Element* flbl = app.main_window().doc->root().find("dock-drop-preview-label");
    JAGE_CHECK(flbl != nullptr && flbl->text() == "Detach as Floating Window");
    send_mouse(app, p::EventType::MouseUp, 600.0f, 10.0f);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(app.layout().floating().size() == 1 && app.windows().size() == 2);
}

// Floating windows keep position, size, and display per project and clamp cleanly if a monitor is disconnected.
JAGE_TEST(docking, floating_window_persists_position_size_and_display_across_restart) {
    const jage::test::TempDir temp("dock-float");
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", p::join(temp.path(), "editor-layouts.json"));
    const std::string proj = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj, "FloatProj", error));

    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        app.set_size(1280, 800);
        JAGE_CHECK(app.open_project(proj, error) && app.frame(0.016f));
        JAGE_CHECK(s.run("window.undock", obj({{"panel", j::Value("inspector")}})).ok && app.frame(0.016f));
        JAGE_CHECK(app.windows().size() == 2 && app.layout().floating().size() == 1);

        // Move and resize the floating window and assign a display name.
        jage::ui::HostWindow& fw = *app.windows()[1];
        fw.display = "Studio Display";
        p::Event mv;
        mv.type = p::EventType::WindowMoved;
        mv.x = 340.0f;
        mv.y = 190.0f;
        app.handle_event(fw, mv);
        p::Event rs;
        rs.type = p::EventType::WindowResize;
        rs.width = 560;
        rs.height = 440;
        rs.dpi_scale = 1.0f;
        app.handle_event(fw, rs);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(std::fabs(app.layout().floating()[0].x - 340.0f) < 1.0f);
        JAGE_CHECK(std::fabs(app.layout().floating()[0].y - 190.0f) < 1.0f);
        JAGE_CHECK(std::fabs(app.layout().floating()[0].width - 560.0f) < 1.0f);
        JAGE_CHECK(std::fabs(app.layout().floating()[0].height - 440.0f) < 1.0f);
        JAGE_CHECK(app.layout().floating()[0].display == "Studio Display");
        JAGE_CHECK(s.save_preferences(error));
    }

    // Restart in a fresh Session and EditorApp: floating window comes back at its saved position, size, and display.
    {
        ed::Session s2;
        s2.autosave_enabled = false;
        ed::EditorApp app2(s2, true);
        JAGE_CHECK(app2.init(error));
        app2.set_size(1280, 800);
        JAGE_CHECK(app2.open_project(proj, error) && app2.frame(0.016f));
        JAGE_CHECK(app2.layout().floating().size() == 1 && app2.windows().size() == 2);
        const ed::FloatingGroup& fg = app2.layout().floating()[0];
        JAGE_CHECK(std::fabs(fg.x - 340.0f) < 1.0f && std::fabs(fg.y - 190.0f) < 1.0f);
        JAGE_CHECK(std::fabs(fg.width - 560.0f) < 1.0f && std::fabs(fg.height - 440.0f) < 1.0f);
        JAGE_CHECK(fg.display == "Studio Display");
        const jage::ui::HostWindow& fw2 = *app2.windows()[1];
        JAGE_CHECK(fw2.x == 340 && fw2.y == 190 && fw2.points_width() == 560 && fw2.points_height() == 440 && fw2.display == "Studio Display");
    }

    // Multi-display placement: restores onto the named second monitor, and clamps onto primary if disconnected.
    const std::vector<p::DisplayInfo> dual = {
        {"Primary", 0, 25, 1920, 1055, 2.0f, true},
        {"SideMonitor", 1920, 0, 2560, 1440, 2.0f, false},
    };
    ed::FloatingGroup g;
    g.x = 2120.0f; g.y = 140.0f; g.width = 500.0f; g.height = 380.0f; g.display = "SideMonitor";
    ed::place_floating_on_displays(g, dual);
    JAGE_CHECK(g.display == "SideMonitor" && std::fabs(g.x - 2120.0f) < 0.5f && std::fabs(g.y - 140.0f) < 0.5f);

    const std::vector<p::DisplayInfo> single = {dual[0]};
    ed::place_floating_on_displays(g, single);
    JAGE_CHECK(g.display == "Primary" && g.x >= 0.0f && g.x + g.width <= 1920.0f && g.y >= 25.0f && g.y + g.height <= 1080.0f);
}

// Maximise via Shift+Space, tab double-click, and panel.maximise command; reopening a closed panel from Window restores it.
JAGE_TEST(docking, panel_maximise_and_reopen_closed_panel) {
    const jage::test::TempDir temp("dock-max");
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", p::join(temp.path(), "editor-layouts.json"));
    const std::string proj = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj, "MaxProj", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.open_project(proj, error) && app.frame(0.016f));

    const float normal_vp_w = rect_of(app, "panel-viewport").width;
    const std::string original_layout = app.layout().text();

    // Hover Scene view and press Shift+Space -> maximises viewport to full width.
    const jage::ui::Rect vpr = rect_of(app, "panel-viewport");
    send_mouse(app, p::EventType::MouseMove, vpr.x + vpr.width * 0.5f, vpr.y + vpr.height * 0.5f);
    p::Event shift_space;
    shift_space.type = p::EventType::KeyDown;
    shift_space.key = p::Key::Space;
    shift_space.mods.shift = true;
    JAGE_CHECK(app.run_shortcut(shift_space) && app.frame(0.016f));
    JAGE_CHECK(app.layout().is_maximised() && app.layout().maximised() == "viewport");
    JAGE_CHECK(app.main_window().doc->root().find("restore-viewport") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("panel-inspector") == nullptr);
    JAGE_CHECK(rect_of(app, "panel-viewport").width > normal_vp_w + 200.0f);

    // Shift+Space again restores the exact original split tree.
    JAGE_CHECK(app.run_shortcut(shift_space) && app.frame(0.016f));
    JAGE_CHECK(!app.layout().is_maximised());
    JAGE_CHECK(app.main_window().doc->root().find("panel-inspector") != nullptr);
    JAGE_CHECK(app.layout().text() == original_layout);

    // Double-click on Inspector tab maximises Inspector, double-click again restores.
    const jage::ui::Rect itr = rect_of(app, "tab-inspector");
    const float ix = itr.x + itr.width * 0.5f, iy = itr.y + itr.height * 0.5f;
    send_mouse(app, p::EventType::MouseDown, ix, iy);
    send_mouse(app, p::EventType::MouseUp, ix, iy);
    send_mouse(app, p::EventType::MouseDown, ix, iy);
    send_mouse(app, p::EventType::MouseUp, ix, iy);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(app.layout().is_maximised() && app.layout().maximised() == "inspector");
    const jage::ui::Rect itr2 = rect_of(app, "tab-inspector");
    send_mouse(app, p::EventType::MouseDown, itr2.x + itr2.width * 0.5f, itr2.y + itr2.height * 0.5f);
    send_mouse(app, p::EventType::MouseUp, itr2.x + itr2.width * 0.5f, itr2.y + itr2.height * 0.5f);
    send_mouse(app, p::EventType::MouseDown, itr2.x + itr2.width * 0.5f, itr2.y + itr2.height * 0.5f);
    send_mouse(app, p::EventType::MouseUp, itr2.x + itr2.width * 0.5f, itr2.y + itr2.height * 0.5f);
    JAGE_CHECK(app.frame(0.016f) && !app.layout().is_maximised());

    // Closing a panel by mistake and reopening it from the Window menu brings it back cleanly.
    JAGE_CHECK(s.run("window.close", obj({{"panel", j::Value("hierarchy")}})).ok && app.frame(0.016f));
    JAGE_CHECK(s.run("window.close", obj({{"panel", j::Value("console")}})).ok && app.frame(0.016f));
    JAGE_CHECK(!app.layout().contains("hierarchy") && !app.layout().contains("console"));
    const auto win_items = ed::menu_items(s, app.layout(), "Window", [&](std::string_view cmd, const j::Value& params) { (void)s.run(cmd, params); });
    for (const std::string& pid : {"hierarchy", "console"}) {
        auto it = std::ranges::find(win_items, "window.show:" + pid, &jage::ui::MenuItem::name);
        JAGE_CHECK(it != win_items.end() && !it->checked && it->run != nullptr);
        if (it != win_items.end() && it->run) it->run();
        JAGE_CHECK(app.frame(0.016f));
    }
    JAGE_CHECK(app.layout().contains("hierarchy") && app.layout().contains("console"));
    JAGE_CHECK(app.layout().find_panel("console") == app.layout().find_panel("assets"));
}

// Named layouts in Window > Layouts, layout.save/load/reset, panel.maximise, MCP/CLI twins, and optional 2880x1800 stills.
namespace {
constexpr std::string_view kBench = R"({"version": 1, "root": {"id": 1, "split": "horizontal", "ratio": 0.5, "first": {"id": 2, "tabs": ["viewport"], "active": 0}, "second": {"id": 3, "tabs": ["console"], "active": 0}}, "floating": []})";
}
JAGE_EDITOR_LAYOUT(.id = "test.bench", .title = "Test Bench", .layout = kBench);

JAGE_TEST(docking, a_library_brings_a_layout) {
    jage::test::TempDir temp("library-layout", false);
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", p::join(temp.path(), "editor-layouts.json"));
    ed::Session s;
    const auto names = [&] {
        std::vector<std::string> out;
        for (const jage::ui::MenuItem& row : ed::menu_items(s, ed::DockLayout{}, "Window/Layouts", {})) out.push_back(row.text);
        return out;
    };
    const std::vector<std::string> rows = names();
    JAGE_CHECK(std::count(rows.begin(), rows.end(), "Test Bench") == 1);
    JAGE_CHECK(s.run("layout.load", obj({{"name", j::Value("test.bench")}})).ok && s.active_layout == "Test Bench");
    ed::DockLayout bench;
    JAGE_CHECK(bench.from_json(s.layout) && bench.panels() == (std::vector<std::string>{"viewport", "console"}));
    // a layout saved under its title takes its place, and the menu has the title once
    JAGE_CHECK(s.run("layout.reset").ok && s.run("layout.save", obj({{"name", j::Value("Test Bench")}})).ok && s.run("layout.load", obj({{"name", j::Value("Test Bench")}})).ok);
    const std::vector<std::string> saved = names();
    JAGE_CHECK(bench.from_json(s.layout) && bench.panels().size() > 2 && std::count(saved.begin(), saved.end(), "Test Bench") == 1);
}

JAGE_TEST(docking, named_layouts_menus_mcp_cli_and_optional_stills) {
    const jage::test::TempDir temp("dock-layouts");
    const std::string layouts_path = p::join(temp.path(), "editor-layouts.json");
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", layouts_path);
    const std::string proj = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj, "LayoutsStudio", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1440, 900);
    JAGE_CHECK(app.open_project(proj, error) && app.frame(0.016f));

    // MCP exposes all four commands.
    ed::McpServer mcp(s);
    const std::string tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* cmd : {"layout.save", "layout.load", "layout.reset", "panel.maximise"})
        JAGE_CHECK(tools.find(cmd) != std::string::npos);

    // Default cannot be overwritten.
    JAGE_CHECK(!s.run("layout.save", obj({{"name", j::Value("Default")}})).ok);

    // Customize layout with a floating Console window, save as LevelDesign, also save WideScene.
    JAGE_CHECK(app.layout().dock("inspector", "assets", ed::DockEdge::Right));
    JAGE_CHECK(app.undock_panel_at("console", 260.0f, 180.0f, 520.0f, 340.0f));
    JAGE_CHECK(app.frame(0.016f));
    const std::string custom_text = app.layout().text();
    JAGE_CHECK(s.run("layout.save", obj({{"name", j::Value("LevelDesign")}})).ok);

    JAGE_CHECK(s.run("layout.reset").ok && app.frame(0.016f));
    JAGE_CHECK(app.layout().floating().empty() && app.windows().size() == 1 && s.active_layout == "Default");
    JAGE_CHECK(app.layout().dock("hierarchy", "inspector", ed::DockEdge::Bottom));
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.run("layout.save", obj({{"name", j::Value("WideScene")}})).ok);

    // Load LevelDesign back: restores custom split AND floating console window position/size.
    JAGE_CHECK(s.run("layout.load", obj({{"name", j::Value("LevelDesign")}})).ok && app.frame(0.016f));
    JAGE_CHECK(app.layout().text() == custom_text && app.layout().floating().size() == 1 && app.windows().size() == 2);
    JAGE_CHECK(std::fabs(app.layout().floating()[0].x - 260.0f) < 1.0f && std::fabs(app.layout().floating()[0].width - 520.0f) < 1.0f);

    // Window > Layouts submenu lists Save Layout..., Default, LevelDesign (checked), WideScene.
    const auto win_items = ed::menu_items(s, app.layout(), "Window", [](std::string_view, const j::Value&) {});
    auto layouts_sub = std::ranges::find(win_items, "Layouts", &jage::ui::MenuItem::name);
    JAGE_CHECK(layouts_sub != win_items.end());
    if (layouts_sub != win_items.end()) {
        auto find_sub = [&](std::string_view name) -> const jage::ui::MenuItem* {
            for (const jage::ui::MenuItem& m : layouts_sub->items) if (m.name == name) return &m;
            return nullptr;
        };
        JAGE_CHECK(find_sub("layout.save") != nullptr);
        JAGE_CHECK(find_sub("layout.reset:Default") != nullptr && !find_sub("layout.reset:Default")->checked);
        const jage::ui::MenuItem* ld = find_sub("layout.load:LevelDesign");
        const jage::ui::MenuItem* ws = find_sub("layout.load:WideScene");
        JAGE_CHECK(ld != nullptr && ld->checked && ws != nullptr && !ws->checked);
    }
    auto max_row = std::ranges::find(win_items, "panel.maximise", &jage::ui::MenuItem::name);
    JAGE_CHECK(max_row != win_items.end() && !max_row->shortcut.empty());

    // CLI twin smoke test via jage edit.
    p::ProcessResult cli_res;
    const std::vector<std::string_view> cli_args = {"edit", "layout.reset", "--project", proj};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, cli_res, 0));
    JAGE_CHECK(cli_res.stdout_text.find("Default") != std::string::npos);

    // Optional 2880x1800 Retina stills capture (JAGE_EDITOR_DOCKING_STILLS).
    std::string stills_dir;
    if (p::get_env("JAGE_EDITOR_DOCKING_STILLS", stills_dir) && !stills_dir.empty() && app.device() != nullptr && app.device()->capabilities().backend != jage::rhi::Backend::Null) {
        JAGE_CHECK(s.run("layout.reset").ok && app.frame(0.016f));
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok);
        app.set_dpi(2.0f);
        app.set_size(1440, 900);
        JAGE_CHECK(app.frame(0.016f));
        std::vector<std::uint8_t> px;

        auto vp_group = [&]() {
            jage::ui::Element* panel = app.main_window().doc->root().find("panel-viewport");
            return panel != nullptr && panel->parent() != nullptr ? panel->parent()->box().world : jage::ui::Rect{};
        };

        // 01: Edge drop preview (Left of Scene view).
        const jage::ui::Rect vr = vp_group();
        JAGE_CHECK(drag_tab_hover(app, "inspector", vr.x + vr.width * 0.08f, vr.y + vr.height * 0.50f));
        JAGE_CHECK(app.screenshot(px, error));
        save_still_png(p::join(stills_dir, "01-drop-preview-edge.png"), 2880, 1800, px);

        // 02: Center tab drop preview (as tab on Scene view).
        send_mouse(app, p::EventType::MouseMove, vr.x + vr.width * 0.50f, vr.y + vr.height * 0.50f);
        JAGE_CHECK(app.screenshot(px, error));
        save_still_png(p::join(stills_dir, "02-drop-preview-tab.png"), 2880, 1800, px);

        // 03: Floating window detach preview (outside dock-root).
        send_mouse(app, p::EventType::MouseMove, 720.0f, 18.0f);
        JAGE_CHECK(app.screenshot(px, error));
        save_still_png(p::join(stills_dir, "03-drop-preview-float.png"), 2880, 1800, px);

        // Cancel drag cleanly.
        p::Event esc;
        esc.type = p::EventType::KeyDown;
        esc.key = p::Key::Escape;
        app.handle_event(esc);
        send_mouse(app, p::EventType::MouseUp, 720.0f, 18.0f);
        JAGE_CHECK(app.frame(0.016f));

        // 04: Maximised Scene view via panel.maximise.
        JAGE_CHECK(s.run("panel.maximise", obj({{"panel", j::Value("viewport")}})).ok && app.frame(0.016f));
        JAGE_CHECK(app.screenshot(px, error));
        save_still_png(p::join(stills_dir, "04-panel-maximised.png"), 2880, 1800, px);

        // 05: Restore layout and open Window > Layouts submenu showing saved named layouts.
        JAGE_CHECK(s.run("panel.maximise", obj({{"maximised", j::Value(false)}})).ok && app.frame(0.016f));
        JAGE_CHECK(app.open_menu("Window/Layouts") && app.frame(0.016f));
        JAGE_CHECK(app.screenshot(px, error));
        save_still_png(p::join(stills_dir, "05-window-layouts-menu.png"), 2880, 1800, px);
    }
}

// How a person arranges the window is no edit: a splitter, a tab and the window's size leave Cmd+Z to the last change of the scene.
JAGE_TEST(docking, splitters_tabs_and_window_sizes_are_no_undo_steps) {
    const jage::test::TempDir temp("dock-steps");
    const ScopedEnv env_layouts("JAGE_EDITOR_LAYOUTS", p::join(temp.path(), "editor-layouts.json"));
    const std::string proj = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj, "DockSteps", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1200, 800);
    JAGE_CHECK(app.open_project(proj, error) && app.frame(0.016f) && s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok && app.frame(0.016f));
    const std::size_t entities = s.active()->doc->all().size(), steps = s.undo_mark();
    const std::string before = app.layout().text();
    for (std::uint32_t id = 0; id < 64; ++id)
        if (app.main_window().doc->root().find("handle-" + std::to_string(id)) != nullptr) {
            const jage::ui::Rect r = app.main_window().doc->root().find("handle-" + std::to_string(id))->box().world;
            const float x = r.x + r.width / 2, y = r.y + r.height / 2;
            send_mouse(app, p::EventType::MouseDown, x, y);
            send_mouse(app, p::EventType::MouseMove, x + 40, y + 40);
            send_mouse(app, p::EventType::MouseUp, x + 40, y + 40);
            JAGE_CHECK(app.frame(0.016f));
            break;
        }
    JAGE_CHECK(app.layout().text() != before);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("console")}})).ok && app.frame(0.016f));
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("project")}})).ok && app.frame(0.016f));
    app.set_size(1000, 700);
    JAGE_CHECK(app.frame(0.016f) && s.undo_mark() == steps);
    const std::string arranged = app.layout().text();
    JAGE_CHECK(s.run("edit.undo").ok && app.frame(0.016f));
    JAGE_CHECK(s.active()->doc->all().size() == entities - 1 && app.layout().text() == arranged);
}
