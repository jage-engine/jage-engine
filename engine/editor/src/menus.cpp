// The menu bar's rows, the refusals of their commands and the parameters a command asks for.
#include "object_brush.hpp"
#include "editor_code.hpp"
#include "scene_tool.hpp"
#include "view_tools.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/menus.hpp"
#include "editor_code.hpp"
#include "jage/editor/preferences.hpp"

#include <algorithm>

#include "jage/editor/commands.hpp"
#include "jage/editor/create_objects.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/tour.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/natural.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

constexpr std::string_view kBar[] = {"File", "Edit", "Entity", "View", "Play", "Tools", "Window", "Help"};

constexpr MenuRow kRows[] = {
    {"File", "scene.new"},
    {"File/Open Scene", "scene.open", MenuList::Scenes},
    {"File/Open Scene", ""},
    {"File/Open Scene", "world.open", MenuList::Worlds},
    {"File/New Asset", "asset.folder.new"},
    {"File/New Asset", "material.new"},
    {"File/New Asset", "asset.scene.new"},
    {"File/New Asset", "prefab.new"},
    {"File/New Asset", "prefab.variant.new"},
    {"File/New Asset", "script.new", MenuList::None, R"({"kind": "cs"})", "New C# Script"},
    {"File", ""},
    {"File", "scene.save"},
    {"File", "scene.save-all"},
    {"File", ""},
    {"File", "scene.close"},
    {"File", "world.close"},
    {"File", ""},
    {"File", "asset.document.rename"},
    {"File/Delete Scene", "asset.document.delete", MenuList::Scenes},
    {"File", ""},
    {"File", "project.new"},
    {"File", "project.open"},
    {"File", "project.close"},
    {"File", "project.update"},
    {"File", "launcher.open"},
    {"File", ""},
    {"File", "build.and-run"},
    {"File", "window.show", MenuList::None, R"({"panel": "build"})", "Build"},
    {"File", "window.show", MenuList::None, R"({"panel": "settings"})", "Project Settings"},
    {"File", ""},
    {"File", "editor.restart"},
    {"File", "window.quit"},

    {"Edit", "edit.undo"},
    {"Edit", "edit.redo"},
    {"Edit", ""},
    {"Edit", "entity.cut"},
    {"Edit", "entity.copy"},
    {"Edit", "entity.paste"},
    {"Edit", "entity.duplicate"},
    {"Edit", "entity.delete"},
    {"Edit", "entity.rename"},
    {"Edit", ""},
    {"Edit", "selection.all"},
    {"Edit", "selection.clear"},
    {"Edit", "view.focus"},
    {"Edit", ""},
    {"Edit", "view.snap"},
    {"Edit", ""},
    {"Edit/Code Editor", "script.ide", MenuList::CodeEditors},
    {"Edit", ""},
    {"Edit", "prefs.open"},

    {"Entity/Create", "object.create", MenuList::Objects},
    {"Entity", "entity.group"},
    {"Entity", "prefab.instantiate"},
    {"Entity/Prefab", "prefab.new"},
    {"Entity/Prefab", "prefab.variant.new"},
    {"Entity/Prefab", "prefab.create"},
    {"Entity/Prefab", "prefab.open"},
    {"Entity/Prefab", "prefab.back"},
    {"Entity/Prefab", ""},
    {"Entity/Prefab", "prefab.apply"},
    {"Entity/Prefab", "prefab.revert"},
    {"Entity/Prefab", ""},
    {"Entity/Prefab", "prefab.unpack", MenuList::None, R"({"complete": false})", "Unpack Prefab"},
    {"Entity/Prefab", "prefab.unpack", MenuList::None, R"({"complete": true})", "Unpack Prefab Completely"},
    {"Entity/Prefab", ""},
    {"Entity/Prefab", "prefab.select-instances"},
    {"Entity/Prefab", "prefab.replace"},
    {"Entity", "model.place"},
    {"Entity", ""},
    {"Entity", "component.add"},
    {"Entity", "transform.drop"},
    {"Entity", "transform.drop", MenuList::None, R"({"align": true})", "Drop to Ground (Align to Normal)"},
    {"Entity", "transform.snap"},
    {"Entity", "transform.align_to_view"},
    {"Entity", "view.to_selection"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "x", "to": "min"})", "Align X Min"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "x", "to": "center"})", "Align X Centre"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "x", "to": "max"})", "Align X Max"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "x", "to": "primary"})", "Align X to Primary"},
    {"Entity/Align", ""},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "y", "to": "min"})", "Align Y Min"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "y", "to": "center"})", "Align Y Centre"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "y", "to": "max"})", "Align Y Max"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "y", "to": "primary"})", "Align Y to Primary"},
    {"Entity/Align", ""},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "z", "to": "min"})", "Align Z Min"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "z", "to": "center"})", "Align Z Centre"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "z", "to": "max"})", "Align Z Max"},
    {"Entity/Align", "transform.align", MenuList::None, R"({"axis": "z", "to": "primary"})", "Align Z to Primary"},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "x", "mode": "positions"})", "Distribute X Positions"},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "y", "mode": "positions"})", "Distribute Y Positions"},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "z", "mode": "positions"})", "Distribute Z Positions"},
    {"Entity/Distribute", ""},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "x", "mode": "gaps"})", "Distribute X Gaps"},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "y", "mode": "gaps"})", "Distribute Y Gaps"},
    {"Entity/Distribute", "transform.distribute", MenuList::None, R"({"axis": "z", "mode": "gaps"})", "Distribute Z Gaps"},
    {"Entity", ""},
    {"Entity/Physics", "physics.body.add"},
    {"Entity/Physics", "physics.collider.add"},
    {"Entity/Physics", "physics.joint.add"},
    {"Entity/Physics", ""},
    {"Entity/Physics", "physics.drop"},
    {"Entity/CSG", "csg.combine.create"},
    {"Entity/CSG", "csg.brush.create"},
    {"Entity/CSG", ""},
    {"Entity/CSG", "csg.rebuild"},
    {"Entity/CSG", "csg.collider"},
    {"Entity/CSG", "csg.bake"},
    {"Entity/Particle Effect", "vfx.add", MenuList::Effects},
    {"Entity", "region.add"},
    {"Entity/Spline", "spline.add"},
    {"Entity/Spline", "spline.point.add"},
    {"Entity/Spline", "spline.point.drop"},
    {"Entity/Spline", ""},
    {"Entity/Spline", "spline.array"},
    {"Entity/Spline", "spline.sweep"},
    {"Entity/Water", "ocean.add"},
    {"Entity/Water", "water.add"},
    {"Entity/Water", "buoyant.add"},
    {"Entity/Sprite", "sprite.reset_size"},
    {"Entity/Sprite", "sprite.mask_fit"},

    {"View", "tool.hand"},
    {"View", "tool.select"},
    {"View", "tool.move"},
    {"View", "tool.rotate"},
    {"View", "tool.scale"},
    {"View", "tool.rect"},
    {"View", "tool.transform"},
    {"View", "tool.spline"},
    {"View", "tool.paint"},
    {"View/Scene Tools", "tool.scene", MenuList::SceneTools},
    {"View", ""},
    {"View", "view.pivot"},
    {"View", "view.space"},
    {"View", ""},
    {"View", "view.focus"},
    {"View", "view.to_selection"},
    {"View", "world.go_to"},
    {"View/Camera View", "view.2d"},
    {"View/Camera View", "view.game_pixels"},
    {"View/Camera View", "view.projection"},
    {"View/Camera View", ""},
    {"View/Camera View", "view.front"},
    {"View/Camera View", "view.back"},
    {"View/Camera View", "view.right"},
    {"View/Camera View", "view.left"},
    {"View/Camera View", "view.top"},
    {"View/Camera View", "view.bottom"},
    {"View", ""},
    {"View", "view.hide"},
    {"View", "view.isolate"},
    {"View", "view.show_all"},
    {"View", "view.lock"},
    {"View", "view.unlock_all"},
    {"View", ""},
    {"View/Draw Mode", "view.draw_mode", MenuList::DrawModes},
    {"View/Overlays", "view.overlays", MenuList::Gizmos},
    {"View/Overlays", ""},
    {"View/Overlays", "view.overlays", MenuList::None, R"({"kind": "tiles"})", "Tile Layers"},
    {"View/Overlays", "view.overlays", MenuList::None, R"({"kind": "lights_2d"})", "2D Lights"},
    {"View/Overlays", "view.overlays", MenuList::None, R"({"kind": "occluders_2d"})", "Shadow Outlines"},
    {"View/Overlays", "view.overlays", MenuList::None, R"({"kind": "camera_2d"})", "2D Camera"},
    {"View/Overlays", "view.overlays", MenuList::None, R"({"kind": "colliders_2d"})", "2D Colliders"},
    {"View", "view.light"},
    {"View", "view.brightness"},
    {"View/Effects", "view.effects", MenuList::None, "", "All Effects"},
    {"View/Effects", ""},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "sky"})", "Sky"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "clouds"})", "Clouds"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "fog"})", "Fog"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "precipitation"})", "Rain and Snow"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "post"})", "Post-Processing"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "particles"})", "Particles"},
    {"View/Effects", "view.effects", MenuList::None, R"({"effect": "motion"})", "Moving Plants and Water"},
    {"View", "view.animate"},
    {"View/Scene View Systems", "view.systems", MenuList::Systems},
    {"View", "view.screenshot"},
    {"View", "view.screenshot_folder"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"show": "selected"})", "Selected"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"show": "all"})", "All"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"show": "none"})", "None"},
    {"View/Helpers", ""},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "colliders"})", "Colliders"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "water"})", "Water and Buoyancy"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "zones"})", "Weather Zones"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "splines"})", "Splines"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "ar"})", "AR Routes"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "chunks"})", "Chunk Outlines"},
    {"View/Helpers", "view.helpers", MenuList::None, R"({"kind": "traversal"})", "Traversal Query"},
    {"View/Render Scale", "view.scale", MenuList::None, R"({"scale": "auto"})", "Auto"},
    {"View/Render Scale", "view.scale", MenuList::None, R"({"scale": 100})", "100%"},
    {"View/Render Scale", "view.scale", MenuList::None, R"({"scale": 75})", "75%"},
    {"View/Render Scale", "view.scale", MenuList::None, R"({"scale": 50})", "50%"},
    {"View/Render Scale", ""},
    {"View/Render Scale", "view.frame_time"},
    {"View", "gizmo.icons"},
    {"View", "camera.preview"},
    {"View", ""},
    {"View", "console.clear"},

    {"Play", "play.start"},
    {"Play", "play.from_view"},
    {"Play/Play Scene", "play.scene", MenuList::Scenes},
    {"Play", "play.pause"},
    {"Play", "play.step"},
    {"Play", "play.stop"},
    {"Play", ""},
    {"Play", "game.focus"},
    {"Play/Simulation Speed", "sim.speed", MenuList::None, R"({"scale": "1/4", "pace": "realtime"})", "Quarter Speed"},
    {"Play/Simulation Speed", "sim.speed", MenuList::None, R"({"scale": "1", "pace": "realtime"})", "Real Time"},
    {"Play/Simulation Speed", "sim.speed", MenuList::None, R"({"scale": "2", "pace": "realtime"})", "2x"},
    {"Play/Simulation Speed", "sim.speed", MenuList::None, R"({"scale": "10", "pace": "realtime"})", "10x"},
    {"Play/Simulation Speed", "sim.speed", MenuList::None, R"({"scale": "1", "pace": "unbounded"})", "As Fast as Possible"},
    {"Play", ""},
    {"Play", "play.debug_code"},
    {"Play", "net.play"},
    {"Play", "run.record"},

    {"Tools", "asset.import"},
    {"Tools", "textureset.import"},
    {"Tools", "model.import"},
    {"Tools", "blender.open"},
    {"Tools", "asset.scan"},
    {"Tools", "cache.clear"},
    {"Tools", "scene.empty_dead_names"},
    {"Tools", ""},
    {"Tools/New Script", "script.new", MenuList::ScriptKinds},
    {"Tools", "script.build"},
    {"Tools", "script.schemas"},
    {"Tools", "extension.trust"},
    {"Tools", "script.reload"},
    {"Tools", ""},
    {"Tools", "impostor.switch"},
    {"Tools", "impostor.bake"},
    {"Tools", "hlod.bake"},
    {"Tools", "probe.capture"},
    {"Tools", "view.refresh_lighting"},
    {"Tools", "scene.validate"},
    {"Tools", "world.fit_bounds"},
    {"Tools", ""},
    {"Tools", "tools.run", MenuList::Tools},

    {"Window", "window.show", MenuList::Panels},
    {"Window", ""},
    {"Window", "panel.maximise"},
    {"Window/Layouts", "layout.save"},
    {"Window/Layouts", ""},
    {"Window/Layouts", "layout.reset", MenuList::None, "", "Default"},
    {"Window/Layouts", "layout.load", MenuList::Layouts},
    {"Window", ""},
    {"Window", "window.show", MenuList::None, R"({"panel": "palette"})", "Command Palette"},
    {"Window", "window.reset-layout"},

    {"Help", "help.manual", MenuList::Guides},
    {"Help", "help.manual"},
    {"Help", "help.logs"},
    {"Help", "crash.reveal"},
    {"Help", ""},
    {"Help", "tour.start"},
    {"Help", "tour.skip"},
    {"Help", ""},
    {"Help", "help.licences"},
    {"Help", ""},
    {"Help", "help.about"},
};

// The Window menu's groups; a panel no group names joins the last.
constexpr std::string_view kPanelGroups[][10] = {
    {"viewport", "game", "hierarchy", "inspector", "assets", "console"},
    {"script", "shadergraph", "vfxgraph", "particles", "animgraph", "animtimeline", "sequencer", "avatar", "audio"},
    {"build", "settings", "preferences", "packages", "library"},
    {"profiler", "validation", "session", "annotations", "world_audit"},
};

// The commands that act on the selection when their id is left out.
constexpr std::string_view kOnSelection[] = {"entity.duplicate", "entity.copy", "entity.cut", "entity.group", "hierarchy.reveal", "entity.delete", "entity.rename", "component.add", "prefab.create", "prefab.replace", "transform.align", "transform.align_to_view", "transform.distribute", "transform.drop", "transform.snap", "view.focus", "view.to_selection", "view.hide", "view.isolate", "view.lock", "physics.body.add", "physics.collider.add", "physics.joint.add", "physics.drop",
                                             "csg.collider", "csg.bake", "spline.point.add", "spline.point.drop", "spline.array", "spline.sweep", "buoyant.add", "sprite.reset_size", "sprite.mask_fit", "probe.capture"};
constexpr std::string_view kInPlay[] = {"script.reload", "play.pause", "play.step", "play.stop", "play.keep", "play.changes", "sim.speed", "game.focus"};

constexpr CommandAsk kAsks[] = {
    {"scene.new", "name", AskKind::Text, "the new scene's name"},
    {"scene.open", "name", AskKind::List, "a scene of the project"},
    {"play.scene", "name", AskKind::List, "the scene to play"},
    {"asset.document.rename", "name", AskKind::Text, "the active scene's new name"},
    {"asset.document.delete", "path", AskKind::List, "a scene or prefab of the project"},
    {"world.open", "world", AskKind::List, "a streamed world of the project"},
    {"entity.rename", "name", AskKind::Text, "the entity's new name"},
    {"component.add", "type", AskKind::List, "a component type"},
    {"prefab.instantiate", "path", AskKind::List, "a prefab of the project"},
    {"prefab.create", "name", AskKind::Text, "the new prefab's name"},
    {"prefab.open", "path", AskKind::List, "a prefab of the project"},
    {"prefab.replace", "path", AskKind::List, "a prefab of the project"},
    {"prefab.variant.new", "variant_of", AskKind::List, "a prefab of the project"},
    {"vfx.add", "effect", AskKind::List, "a particle effect"},
    {"script.new", "kind", AskKind::List, "the script's language"},
    {"window.show", "panel", AskKind::List, "a panel"},
    {"window.dock", "panel", AskKind::List, "the panel to dock"},
    {"window.dock", "beside", AskKind::List, "the open panel it joins as a tab"},
    {"layout.save", "name", AskKind::Text, "a name for this layout"},
    {"layout.load", "name", AskKind::List, "a saved layout"},
    {"shortcuts.use", "set", AskKind::List, "a key set"},
    {"view.draw_mode", "mode", AskKind::List, "a scene view draw mode"},
    {"project.open", "folder", AskKind::Folder, "Open Project"},
    {"project.new", "folder", AskKind::Folder, "New Project: an empty folder"},
    {"model.import", "file", AskKind::ModelFile, "Import Model"},
    {"asset.import", "files", AskKind::Files, "Import Files"},
    {"textureset.import", "files", AskKind::Files, "Bring In Texture Set"},
};

Value parsed(std::string_view text) {
    Value v{Object{}};
    core::json::ParseError error;
    if (!text.empty() && !core::json::parse(text, v, error)) return Value(Object{});
    return v;
}
template <typename List> bool one_of(const List& list, std::string_view name) { return std::find(std::begin(list), std::end(list), name) != std::end(list); }

bool command_checked(Session& s, std::string_view command) {
    if (command.starts_with("tool.")) return command.substr(5) == s.tool;
    if (command == "view.snap") return s.snap.enabled;
    if (command == "view.overlays") return s.overlays;
    if (command == "view.animate") return s.view_animate;
    if (command == "view.light") return s.view_neutral;
    if (command == "view.effects") return view_effects_on(s);
    if (command == "view.brightness") return view_brightness_fixed(s);
    if (command == "view.frame_time") return s.view_frame_time;
    if (command == "view.projection") return s.camera.orthographic;
    if (command == "view.2d") return s.camera.mode_2d;
    if (command == "view.game_pixels") return s.camera.mode_2d && s.view_game_pixels;
    if (command == "view.front") return camera_axis(s.camera) == ViewAxis::Front;
    if (command == "view.back") return camera_axis(s.camera) == ViewAxis::Back;
    if (command == "view.right") return camera_axis(s.camera) == ViewAxis::Right;
    if (command == "view.left") return camera_axis(s.camera) == ViewAxis::Left;
    if (command == "view.top") return camera_axis(s.camera) == ViewAxis::Top;
    if (command == "view.bottom") return camera_axis(s.camera) == ViewAxis::Bottom;
    if (command == "world.overlay") return s.world_editing() != nullptr && helper_kind_on(s, HelperKind::Chunks);
    if (command == "gizmo.icons") return scene_gizmo_icons_visible(s);
    if (command == "camera.preview") return camera_preview_visible(s);
    if (command == "play.pause") return s.playing() && s.paused();
    if (command == "play.debug_code") return s.debug_code;
    return false;
}

// Builds the rows of one menu from the table.
struct Builder {
    Session& s;
    const DockLayout& layout;
    const CommandChoice& choose;

    ui::MenuItem item(std::string_view command, const Value& params, std::string title = {}, std::string_view key = {}) const {
        const EditorCommand* c = find_editor_command(s, command);
        ui::MenuItem m;
        m.name = std::string(command) + (key.empty() ? "" : ":" + std::string(key));
        if (c == nullptr) return m;
        Value effective = params;
        if (command == "prefab.open" && effective.find("path") == nullptr) {
            if (const OpenDocument* d = s.active(); d != nullptr)
                if (const scene::Entity* e = d->doc->find(s.primary()); e != nullptr && e->prefab != nullptr)
                    effective.set("path", Value(e->prefab->path));
        }
        m.text = title.empty() ? std::string(c->title) : std::move(title);
        if (command == "edit.undo" || command == "edit.redo")
            if (const std::string step = s.own_step_title(command == "edit.redo"); !step.empty()) m.text += " " + step;
        const CommandAsk* ask = command_ask(s, command);
        if (ask != nullptr && effective.find(ask->param) == nullptr && !m.text.ends_with("...")) m.text += "...";
        if (key.empty()) m.shortcut = shortcut_label(command_shortcut(s, c->name));
        m.tooltip = command_refusal(s, *c);
        m.enabled = m.tooltip.empty();
        m.checked = command_checked(s, command);
        m.run = [run = choose, name = std::string(command), effective = std::move(effective)] { run(name, effective); };
        return m;
    }
    ui::MenuItem panel(const PanelInfo& p) const {
        ui::MenuItem m = item("window.show", Value(Object{{"panel", Value(std::string(p.id))}}), std::string(p.title), p.id);
        m.shortcut = shortcut_label(p.shortcut);
        m.checked = layout.contains(p.id);
        return m;
    }
    void panels(std::vector<ui::MenuItem>& out) const {
        std::vector<std::string_view> named;
        for (const auto& group : kPanelGroups) {
            for (const std::string_view id : group)
                if (const PanelInfo* p = panel_info(id); p != nullptr) { out.push_back(panel(*p)); named.push_back(id); }
            for (const PanelEntry& e : panel_registry.all())
                if (const PanelInfo* p = !e.menu_beside.empty() && std::ranges::find(group, e.menu_beside) != std::end(group) ? panel_info(e.id) : nullptr; p != nullptr && !one_of(named, e.id)) {
                    out.push_back(panel(*p));
                    named.push_back(e.id);
                }
            if (&group != std::end(kPanelGroups) - 1) out.push_back(ui::MenuItem::line());
        }
        for (const PanelInfo& p : panel_infos()) if (!p.overlay && !one_of(named, p.id)) out.push_back(panel(p));
        const std::vector<const PanelInfo*> windows = window_panel_infos();
        if (!windows.empty()) out.push_back(ui::MenuItem::line());
        for (const PanelInfo* p : windows) out.push_back(panel(*p));
        const auto& code = editor_code(s);
        if (!code.windows.empty()) out.push_back(ui::MenuItem::line());
        for (const auto& [id, window] : code.windows) {
            if (window.info.overlay && code.corners.contains(id)) {
                out.push_back(item("window.close", Value(Object{{"panel", Value(id)}}), window.title, id));
                out.back().checked = true;
            } else out.push_back(panel(window.info));
        }
    }
    // the open ones first, the active one checked
    void scenes(std::vector<ui::MenuItem>& out, std::string_view command) const {
        const bool worlds = command == "world.open";
        const std::vector<SceneChoice> all = scene_choices(s);
        for (const bool open : {true, false}) {
            for (const SceneChoice& c : all) {
                if (c.world != worlds || c.open != open) continue;
                ui::MenuItem m = item(command, Value(Object{{worlds ? "world" : command == "asset.document.delete" ? "path" : "name", Value(c.name)}}), c.name, c.name);
                if (c.dirty) m.text += " *";
                m.checked = c.active;
                if (worlds && c.open) { m.enabled = false; m.tooltip = "the world is open"; }
                out.push_back(std::move(m));
            }
            if (open) out.push_back(ui::MenuItem::line());
        }
    }
    void tools(std::vector<ui::MenuItem>& out) const {
        for (const auto& c : editor_commands(s)) if (c.extension) out.push_back(item(c.name, Value(Object{})));
        for (const scripting::ToolInfo& t : s.project_tools) {
            ui::MenuItem m = item("tools.run", Value(Object{{"name", Value(t.name)}}), t.name, t.name);
            if (m.tooltip.empty()) m.tooltip = t.description;
            out.push_back(std::move(m));
        }
        const auto note = [&](std::string name, std::string text, std::string tooltip) {
            ui::MenuItem m;
            m.name = std::move(name);
            m.text = std::move(text);
            m.tooltip = std::move(tooltip);
            m.enabled = false;
            out.push_back(std::move(m));
        };
        for (const Session::BackgroundProgress& b : s.background())
            if (b.key == "tools.menu") { note("tools-building", "Building the project's C# (" + std::to_string(static_cast<int>(b.seconds)) + " s)", {}); return; }
        if (!s.project_tools_error.empty()) note("tools-error", "No tools: " + s.project_tools_error.substr(0, std::min<std::size_t>(s.project_tools_error.find('\n'), 80)), s.project_tools_error);
    }
    void rows(std::vector<ui::MenuItem>& out, const MenuRow& r) const {
        switch (r.list) {
            case MenuList::None: {
                if (r.command == "launcher.open" && launcher_program().empty()) return;
                if (r.command == "extension.trust" && s.extensions_trusted()) {
                    out.push_back(item(r.command, Value(Object{{"allow", Value(false)}}), "Turn Off Editor Extensions"));
                    return;
                }
                const Value params = r.command == "view.snap" ? Value(Object{{"enabled", Value(!s.snap.enabled)}})
                                   : (r.command == "view.2d" || r.command == "view.game_pixels") ? Value(Object{{"toggle", Value(true)}})
                                   : parsed(r.params);
                const Value* panel_id = r.command == "window.show" ? params.find("panel") : nullptr;
                ui::MenuItem m = item(r.command, params, std::string(r.title), panel_id != nullptr ? std::string_view(panel_id->as_string()) : r.title);
                if (r.command == "view.helpers") {
                    const Value now = helpers_to_json(s.helpers);
                    if (const Value* show = params.find("show")) m.checked = now.find("show")->as_string() == show->as_string();
                    else if (const Value* kind = params.find("kind")) m.checked = now.find(kind->as_string())->as_bool();
                }
                if (r.command == "view.overlays") {
                    m.check = true;
                    if (const Value* kind = params.find("kind")) {
                        const std::string& k = kind->as_string();
                        if (k == "tiles") m.checked = s.view_overlays.tiles;
                        else if (k == "lights_2d") m.checked = s.view_overlays.lights_2d;
                        else if (k == "occluders_2d") m.checked = s.view_overlays.occluders_2d;
                        else if (k == "camera_2d") m.checked = s.view_overlays.camera_2d;
                        else if (k == "colliders_2d") m.checked = s.view_overlays.colliders_2d;
                    } else {
                        m.checked = s.overlays;
                    }
                }
                if (r.command == "view.effects") {
                    m.check = true;
                    if (const Value* effect = params.find("effect"))
                        for (std::size_t i = 0; i < kViewEffects.size(); ++i)
                            if (kViewEffects[i].id == effect->as_string()) m.checked = view_effect_on(s, static_cast<ViewEffect>(i));
                }
                if (const PanelInfo* p = panel_id != nullptr ? panel_info(panel_id->as_string()) : nullptr) m.shortcut = shortcut_label(p->shortcut);
                if (r.command == "panel.maximise") m.checked = layout.is_maximised();
                if (r.command == "layout.reset") m.checked = s.active_layout == "Default";
                out.push_back(std::move(m));
                break;
            }
            case MenuList::Scenes:
            case MenuList::Worlds: scenes(out, r.command); break;
            case MenuList::Panels: panels(out); break;
            case MenuList::Tools: tools(out); break;
            case MenuList::Guides:
                for (const HelpEntry& e : help_menu_entries())
                    out.push_back(item("help.manual", e.guide.empty() ? Value(Object{{"chapter", Value(e.chapter)}}) : Value(Object{{"guide", Value(std::string(e.guide))}}), std::string(e.title), e.title));
                break;
            case MenuList::Objects: {
                const bool prefer_2d = project_view_is_2d(s);
                const auto make_entry = [&](const CreateKind& k) {
                    ui::MenuItem m = item(r.command, Value(Object{{"kind", Value(std::string(k.id))}}), std::string(k.title), k.id);
                    if (std::string why = create_refusal(s, k.id); !why.empty() && m.enabled) { m.enabled = false; m.tooltip = std::move(why); }
                    if (k.id == "empty") if (const EditorCommand* c = find_editor_command(r.command)) m.shortcut = shortcut_label(command_shortcut(s, c->name));
                    return m;
                };
                const auto add_2d_group = [&] {
                    out.push_back(ui::MenuItem::line());
                    ui::MenuItem sub;
                    sub.name = "create-group-2D";
                    sub.text = "2D";
                    for (const CreateKind& k : create_kinds()) if (k.group == "2D") sub.items.push_back(make_entry(k));
                    out.push_back(std::move(sub));
                };
                std::string_view group;
                for (const CreateKind& k : create_kinds()) if (k.group.empty()) out.push_back(make_entry(k));
                if (prefer_2d) add_2d_group();
                for (const CreateKind& k : create_kinds()) {
                    if (k.group.empty() || k.group == "2D") continue;
                    if (k.group != group) {
                        out.push_back(ui::MenuItem::line());
                        ui::MenuItem heading;
                        heading.name = "create-group-" + std::string(k.group);
                        heading.text = k.group;
                        heading.enabled = false;
                        out.push_back(std::move(heading));
                    }
                    group = k.group;
                    out.push_back(make_entry(k));
                }
                if (!prefer_2d) add_2d_group();
                break;
            }
            case MenuList::ScriptKinds:
                for (const ScriptKind& k : script_kinds(s.cpp_scripts)) out.push_back(item(r.command, Value(Object{{"kind", Value(std::string(k.id))}}), std::string(k.title), k.id));
                break;
            case MenuList::CodeEditors:
                for (const std::string_view id : kIdeChoices) {
                    out.push_back(item(r.command, Value(Object{{"ide", Value(std::string(id))}}), std::string(ide_display_name(id)), id));
                    out.back().checked = s.ide == id;
                }
                out.push_back(item("prefs.open", Value(Object{{"page", Value("tools")}}), s.ide == kOwnEditor ? "Other Program (" + editor_form(s.ide_search.own.program).name + ")..." : "Other Program...", kOwnEditor));
                out.back().checked = s.ide == kOwnEditor;
                break;
            case MenuList::Gizmos: {
                out.push_back(item("view.overlays", Value(Object{}), "Show Overlays"));
                out.back().checked = s.overlays;
                out.back().check = true;
                for (const auto& row : editor_code(s).entries) {
                    if (row.find("kind")->as_string() != "gizmo") continue;
                    const auto& name = row.find("name")->as_string();
                    const auto& state = row.find("state")->as_string();
                    const bool on = state == "enabled";
                    out.push_back(item(on ? "extension.disable" : "extension.enable", Value(Object{{"name", Value(name)}}), name, name));
                    auto& m = out.back();
                    m.check = true;
                    m.checked = on;
                    if (state == "faulted") { m.enabled = false; m.tooltip = "Fix the drawer and reload the scripts."; }
                }
                break;
            }
            case MenuList::Systems: {
                out.push_back(item("view.systems", Value(Object{{"on", Value(!s.edit_systems_on)}}), "Run the Project's Systems", "on"));
                out.back().checked = s.edit_systems_on;
                const std::vector<EditSystemsRun::Row> rows = edit_systems(s).rows();
                if (!rows.empty()) out.push_back(ui::MenuItem::line());
                for (const EditSystemsRun::Row& row : rows) {
                    char cost[48] = "";
                    if (row.state == "running") std::snprintf(cost, sizeof cost, "  %.2f ms", row.cpu_ms);
                    else if (row.state == "failed") std::snprintf(cost, sizeof cost, "  failed");
                    const bool runs = row.on && row.state != "failed";
                    out.push_back(item("view.system", Value(Object{{"name", Value(row.name)}, {"on", Value(!runs)}}), row.name + cost, row.name));
                    out.back().checked = runs;
                }
                break;
            }
            case MenuList::SceneTools: {
                SceneTools& own = scene_tools(s);
                const SceneTools::Tool* chosen = own.active();
                for (const SceneTools::Tool& t : own.list()) {
                    out.push_back(item(r.command, Value(Object{{"tool", Value(t.info.type)}}), t.info.title, t.info.type));
                    out.back().checked = chosen == &t;
                }
                const ViewTool* const library = view_tools(s).active();
                for (const ViewTool& t : view_tool_registry.all()) {
                    if (t.offered != nullptr && !t.offered(s)) continue;
                    out.push_back(item(r.command, Value(Object{{"tool", Value(std::string(t.id))}}), std::string(t.title), std::string(t.id)));
                    out.back().checked = library == &t;
                }
                break;
            }
            case MenuList::DrawModes: {
                std::string_view group;
                for (const DrawModeInfo& dm : scene_draw_modes()) {
                    if (!group.empty() && dm.group != group) out.push_back(ui::MenuItem::line());
                    group = dm.group;
                    out.push_back(item(r.command, Value(Object{{"mode", Value(std::string(dm.id))}}), std::string(dm.title), dm.id));
                    out.back().checked = s.draw_mode == dm.id;
                }
                break;
            }
            case MenuList::Effects:
                for (const std::string& e : vfx::builtin_effects()) {
                    std::string title = e;
                    for (std::size_t i = 0; i < title.size(); ++i) {
                        if (title[i] == '_' || title[i] == '-') title[i] = ' ';
                        if ((i == 0 || title[i - 1] == ' ') && title[i] >= 'a' && title[i] <= 'z') title[i] = static_cast<char>(title[i] - 'a' + 'A');
                    }
                    out.push_back(item(r.command, Value(Object{{"effect", Value(e)}}), title, e));
                }
                break;
            case MenuList::Layouts:
                for (const std::string& name : saved_layout_names()) {
                    out.push_back(item(r.command, Value(Object{{"name", Value(name)}}), name, name));
                    out.back().checked = s.active_layout == name;
                }
                for (const LayoutEntry& l : layout_registry.all()) {
                    const std::string title(l.title);
                    if (std::any_of(out.begin(), out.end(), [&](const ui::MenuItem& row) { return row.text == title; })) continue;
                    out.push_back(item(r.command, Value(Object{{"name", Value(title)}}), title, title));
                    out.back().checked = s.active_layout == title;
                }
                break;
        }
    }
    std::vector<ui::MenuItem> menu(std::string_view path) const {
        std::vector<ui::MenuItem> out;
        std::vector<std::string_view> below;
        for (const MenuRow& r : kRows) {
            if (r.menu == path) {
                if (r.command.empty()) out.push_back(ui::MenuItem::line()); else rows(out, r);
            } else if (r.menu.size() > path.size() + 1 && r.menu.starts_with(path) && r.menu[path.size()] == '/') {
                std::string_view rest = r.menu.substr(path.size() + 1);
                rest = rest.substr(0, rest.find('/'));
                if (one_of(below, rest)) continue;
                below.push_back(rest);
                ui::MenuItem m;
                m.name = m.text = std::string(rest);
                m.items = menu(r.menu.substr(0, path.size() + 1 + rest.size()));
                m.enabled = std::any_of(m.items.begin(), m.items.end(), [](const ui::MenuItem& i) { return !i.separator; });
                if (!m.enabled) m.tooltip = s.has_project() ? "the project has none" : "no project is open";
                out.push_back(std::move(m));
            }
        }
        // a list without entries leaves no line of its own
        std::vector<ui::MenuItem> clean;
        for (ui::MenuItem& m : out) if (!m.separator || (!clean.empty() && !clean.back().separator)) clean.push_back(std::move(m));
        if (!clean.empty() && clean.back().separator) clean.pop_back();
        return clean;
    }
};
}  // namespace

std::span<const std::string_view> menu_bar() noexcept { return kBar; }
std::span<const MenuRow> menu_rows() noexcept { return kRows; }

std::vector<ui::MenuItem> menu_items(Session& s, const DockLayout& layout, std::string_view menu, const CommandChoice& choose) { return Builder{s, layout, choose}.menu(menu); }

std::string tools_menu_state(const Session& s) {
    std::string key = s.project_tools_error;
    if (s.commands_revision() != 0) key += "\ncommands " + std::to_string(s.commands_revision());
    for (const scripting::ToolInfo& t : s.project_tools) key += "\n" + t.name;
    for (const Session::BackgroundProgress& b : s.background()) if (b.key == "tools.menu") key += "\n" + std::to_string(static_cast<int>(b.seconds));
    return key;
}

std::string command_refusal(Session& s, const EditorCommand& command) {
    const std::string_view name = command.name;
    if ((command.needs_project || (name == "project.close" && s.project_opening() == nullptr)) && !s.has_project()) return "no project is open";
    const OpenDocument* d = s.active();
    if (command.needs_scene && d == nullptr) return "no scene is open";
    if (one_of(kOnSelection, name) && s.selection().empty() && !(name == "view.focus" && s.terrain_selected())) return "nothing is selected";
    if (name == "entity.paste" && !entities_copied(s)) return "nothing is copied";
    if (name == "transform.align" && s.selection().size() < 2) return "select at least two entities";
    if (name == "transform.distribute" && s.selection().size() < 3) return "select at least three entities";
    if (one_of(kInPlay, name) && !s.playing() && !(name == "play.stop" && (s.play_ready() || s.play_build() != 0 || s.play_waits()))) return "only in play mode";
    if (s.playing() && (name == "edit.undo" || name == "edit.redo")) {
        if (s.play_steps(name == "edit.redo") == 0) return name == "edit.undo" ? "nothing was changed in this Play" : "nothing of this Play was taken back";
    } else if (name == "edit.undo" || name == "edit.redo") {
        const bool undo = name == "edit.undo", world = d != nullptr && s.in_edited_world(d->name);
        const std::size_t steps = world ? (undo ? s.world_editing()->undo.size() : s.world_editing()->redo.size()) : d != nullptr && d->undo != nullptr ? (undo ? d->undo->undo_count() : d->undo->redo_count()) : 0;
        // a stroke of Paint Objects that is not in its scene yet is the newest there is
        const ObjectBrush* const brush = find_object_brush(s);
        const bool stroke = brush != nullptr && (undo ? brush->undoes_released(false) : brush->redoes_released(false));
        if (steps == 0 && s.project_steps(!undo) == 0 && !stroke) return undo ? "nothing to undo" : "nothing to redo";
    }
    if (name == "script.schemas") {
        if (s.playing()) return "stop play mode to sync script components";
        if (s.schema_build() != 0) return "the project's C# is compiling for the Inspector";
        if (!s.project_has_csharp()) return "the project has no C#";
    }
    if (name == "play.debug_code") return s.debug_code_refusal();
    if (name == "play.start" || name == "play.scene" || name == "play.from_view") {
        if (s.playing()) return "play mode runs";
        if (s.play_build() == 0 && s.play_starting()) return "a Play is starting";
        if (s.play_waits()) return "Play waits for the scene that opens";
        if (s.play_build() != 0) return "the project's C# is compiling for Play";
        if (s.play_waits_for_debugger()) return "Play waits until the debugger is detached in your code editor";
        if (s.play_ready()) return s.play_writing() ? "Play waits until the edits are saved" : "Play waits for the shaders of the views";
    }
    if ((name == "world.close" || name == "world.overlay" || name == "world.save" || name == "world.go_to" || name == "world.fit_bounds") && s.world_editing() == nullptr) return "no streamed world is open";
    if (name == "world.open" && s.world_editing() != nullptr) return "the streamed world " + s.world_editing()->world + " is open: close it first";
    if (name == "scene.close" && d == nullptr) return "no scene is open";
    if (name == "scene.close" && s.in_edited_world(d->name)) return d->name + " belongs to the streamed world";
    if (name == "model.place" && s.asset_selection.empty()) return "select a model in the Project panel";
    if (name == "impostor.switch" && s.playing()) return "stop play mode first";
    if (name == "impostor.switch" && s.asset_selection.empty() && s.selection().empty()) return "select a model in the Project panel or an entity";
    if (name == "blender.open" && s.asset_selection.empty() && s.selection().empty()) return "select a model in the Project panel or an entity";
    if (const std::string why = asset_create_refusal(s, name); !why.empty()) return why;
    if (name.starts_with("prefab.")) return prefab_command_refusal(s, name);
    return {};
}

std::string shortcut_label(std::string_view shortcut) {
#ifdef __APPLE__
    constexpr bool kMac = true;
#else
    constexpr bool kMac = false;
#endif
    Shortcut s;
    return !shortcut.empty() && parse_shortcut(shortcut, s) ? ui::shortcut_label(s, kMac) : std::string();
}

const CommandAsk* command_ask(std::string_view command) noexcept {
    for (const CommandAsk& a : kAsks) if (a.command == command) return &a;
    return nullptr;
}

const CommandAsk* command_ask(std::string_view command, const core::json::Value& given) noexcept {
    for (const CommandAsk& a : kAsks) if (a.command == command && given.find(a.param) == nullptr) return &a;
    return nullptr;
}

std::vector<SceneChoice> scene_choices(Session& s) {
    std::vector<SceneChoice> out;
    if (!s.has_project()) return out;
    const OpenDocument* active = s.active();
    const WorldEditing* world = s.world_editing();
    for (const scene::DocumentEntry& e : s.project()->documents()) {
        if (e.kind != "scene" && e.kind != "world") continue;
        SceneChoice c;
        c.name = e.name;
        c.world = e.kind == "world";
        const OpenDocument* d = s.document(e.name);
        c.open = c.world ? world != nullptr && world->world == e.name : d != nullptr;
        c.active = active != nullptr && (c.world ? c.open && s.in_edited_world(active->name) : active == d);
        c.dirty = c.open && s.has_unsaved_changes(c.name);
        out.push_back(std::move(c));
    }
    std::ranges::stable_sort(out, {}, [](const SceneChoice& c) { return std::pair(c.world, text::natural_path_key(c.name)); });
    return out;
}

}  // namespace jage::editor
