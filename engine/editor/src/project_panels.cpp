// source: own, manual 14 "Project windows"
#include "editor_code.hpp"
#include "model_preview.hpp"
#include "jage/editor/panels.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace jage::editor {
using core::json::Array;
using core::json::Object;
using core::json::Value;

void EditorCode::update_windows(Session& s) {
    std::set<std::string, std::less<>> present;
    bool changed = false;
    for (const auto& entry : entries) {
        if (entry.find("kind")->as_string() != "panel" || entry.find("state")->as_string() == "disabled") continue;
        const auto& id = entry.find("name")->as_string();
        if (panel_info(id)) continue;
        present.insert(id);
        const auto [it, added] = windows.try_emplace(id);
        if (!added) continue;
        auto& w = it->second;
        w.title = entry.find("target")->as_string();
        w.corner = entry.find("corner")->as_string();
        w.info = {it->first, w.title, {}, true, w.corner != "Dock"};
        w.style.scope = "project-window-" + std::to_string(scripting::name_id(id));
        changed = true;
    }
    const auto removed = std::erase_if(windows, [&](const auto& item) { return !present.contains(item.first); });
    if (changed || removed) {
        ++windows_revision;
        s.touch("window");
    }
}

bool EditorCode::show_corner(Session& s, std::string_view id, bool show) {
    const auto it = windows.find(id);
    if (it == windows.end() || !it->second.info.overlay) return false;
    if (show) corners.insert(it->first); else corners.erase(it->first);
    s.touch("window");
    return true;
}

namespace {
std::string bind_actions(Session& s, Value& node) {
    if (const auto* command = node.find("command")) {
        const auto& name = command->as_string();
        const auto* c = find_editor_command(s, name);
        const auto& params = *node.find("args");
        if (c) {
            if (auto why = undeclared_params(*c, params); !why.empty()) return why;
            for (const auto& p : c->params) if (p.required && !params.find(p.name))
                return name + " needs a value for " + std::string(p.name) + ".";
        }
        auto why = c ? command_refusal(s, *c) : "Enable " + name + " in the Profiler.";
        if (c && c->extension) for (const auto& entry : editor_code(s).entries)
            if (entry.find("name")->as_string() == name && entry.find("state")->as_string() == "faulted") why = name + " failed. Fix the script and rebuild.";
        if (!why.empty()) {
            node.set("enabled", Value(false));
            node.set("tooltip", Value(std::move(why)));
        }
    } else if (node.find("type")->as_string() == "Button") return "Make panel buttons with CommandButton(title, command, args).";
    for (auto& child : node.find("children")->as_array())
        if (auto why = bind_actions(s, child); !why.empty()) return why;
    return {};
}

const Value& snapshot(Session& s, EditorCode::Window& window) {
    if (!window.view.is_null() && (window.version == s.version() || !window.fault.empty())) return window.view;
    auto& code = editor_code(s);
    const std::string id(window.info.id);
    auto& state = code.window_states.try_emplace(id, Object{}).first->second;
    Array selection;
    for (const auto item : s.selection()) selection.emplace_back(item.str());
    auto answer = code.invoke(s, "panel", {{"name", Value(id)}, {"selection", Value(std::move(selection))}, {"state", state}});
    Value view(Object{{"panel", Value(id)}, {"title", Value(window.title)}, {"corner", Value(window.corner)}});
    if (auto* panel = answer.ok ? answer.value.find("panel") : nullptr) {
        auto& tree = *panel->find("tree");
        window.fault = bind_actions(s, tree);
        if (window.fault.empty() && window.view.is_null()) window.fault = read_panel_styles(window.style, panel->find("styles")->as_array());
        if (window.fault.empty()) {
            state = std::move(*panel->find("state"));
            bind_previews(s, window, tree);
            view.set("tree", std::move(tree));
        } else {
            (void)code.invoke(s, "reject", {{"name", Value(id)}, {"reason", Value(window.fault)}});
        }
    } else window.fault = answer.ok ? "No panel returned. Rebuild the editor scripts." : answer.error;
    if (!window.fault.empty()) {
        window.previews.clear();
        view.set("error", Value(window.fault));
    }
    view.set("state", state);
    window.version = s.version();
    window.view = std::move(view);
    return window.view;
}

void place(Session& s, ui::Element& parent, const Value& node, const EditorCode::Window::Previews& previews) {
    auto& e = add_child(parent, node.find("type")->as_string(), node.find("name")->as_string(),
                        node.find("classes")->as_string(), node.find("text")->as_string());
    e.set_attribute("tooltip", node.find("tooltip")->as_string());
    e.set_enabled(node.find("enabled")->as_bool());
    if (const auto* spec = node.find("preview")) {
        if (const auto* message = spec->find("message")) add_child(e, "Label", "", "jage-dim", message->as_string());
        else place_preview(e, previews.at(node.find("name")->as_string()), node);
    }
    if (const auto* command = node.find("command")) {
        e.on_click = [&s, name = command->as_string(), args = *node.find("args")](ui::Element&) { (void)s.run(name, args); };
    }
    for (const auto& child : node.find("children")->as_array()) place(s, e, child, previews);
}

void fill(Session& s, ui::Element& root, EditorCode::Window& window) {
    const auto& view = snapshot(s, window);
    auto& box = add_child(root, "VisualElement", "content-" + std::string(window.info.id), window.style.scope + " jage-project-content");
    if (const auto* tree = view.find("tree")) {
        attach_panel_styles(box, window.style);
        place(s, box, *tree, window.previews);
    } else add_child(box, "Label", "", "jage-palette-error", window.fault);
}

class ProjectPanel final : public Panel {
public:
    explicit ProjectPanel(std::string_view name) : id_(name) {}
    std::string_view id() const noexcept override { return id_; }
    void build(Session& s, ui::Element& root) override {
        auto& windows = editor_code(s).windows;
        const auto it = windows.find(id_);
        if (it == windows.end()) return;
        auto& scroll = add_child(root, "ScrollView", "scroll-" + id_, "jage-grow");
        fill(s, scroll, it->second);
    }
private:
    std::string id_;
};

void describe_previews(Value& node, const EditorCode::Window::Previews& previews) {
    if (auto* spec = node.find("preview")) previews.at(node.find("name")->as_string())->describe(*spec);
    for (auto& child : node.find("children")->as_array()) describe_previews(child, previews);
}

CommandResult read_panel(Session& s, const CommandArgs& args) {
    const auto id = args.str("panel");
    auto& code = editor_code(s);
    const auto it = code.windows.find(id);
    if (it == code.windows.end()) return CommandResult::fail("No project window named " + id + ". See extension.list.");
    auto& window = it->second;
    const auto& view = snapshot(s, window);
    if (args.command == "panel.orbit") {
        const auto key = args.str("preview");
        const auto found = window.previews.find(key);
        if (found == window.previews.end()) return CommandResult::fail("No preview named " + key + " in " + id + ". See panel.read.");
        auto& preview = *found->second;
        if (!preview.enabled || !preview.model.mesh.id) return CommandResult::fail("Choose an object with a mesh in an enabled preview.");
        const auto* yaw = args.get("yaw");
        const auto* pitch = args.get("pitch");
        if (!yaw || !pitch || !yaw->is_number() || !pitch->is_number() || !std::isfinite(yaw->as_double()) || !std::isfinite(pitch->as_double()))
            return CommandResult::fail("Give yaw and pitch in degrees.");
        preview.orbit(yaw->as_double(), pitch->as_double());
        Value result(Object{{"panel", id}, {"preview", key}});
        preview.describe(result);
        return CommandResult::success(std::move(result));
    }
    Value result = view;
    if (!window.previews.empty()) describe_previews(*result.find("tree"), window.previews);
    return CommandResult::success(std::move(result));
}
constexpr CommandParam kReadPanel[] = {{"panel", "string", "project panel id from extension.list", true}};
constexpr CommandParam kOrbit[] = {kReadPanel[0], {"preview", "string", "ModelPreview name from panel.read", true},
    {"yaw", "number", "angle around the model in degrees", true}, {"pitch", "number", "degrees above the ground, clamped to 0 through 85", true}};
}  // namespace

std::unique_ptr<Panel> make_project_panel(Session& s, std::string_view id) {
    const auto& windows = editor_code(s).windows;
    const auto it = windows.find(id);
    if (it == windows.end() || it->second.info.overlay) return {};
    return std::make_unique<ProjectPanel>(id);
}

void build_project_overlays(Session& s, ui::Element& stage) {
    if (!s.overlays) return;
    auto& code = editor_code(s);
    std::map<std::string, ui::Element*> stacks;
    for (auto& [id, window] : code.windows) {
        if (!window.info.overlay || !code.corners.contains(id)) continue;
        auto*& stack = stacks[window.corner];
        if (!stack) stack = &add_child(stage, "VisualElement", "corner-" + window.corner, "jage-project-stack jage-project-" + window.corner);
        auto& card = add_child(*stack, "VisualElement", "panel-" + id, "jage-project-overlay");
        auto& bar = add_child(card, "VisualElement", "", "jage-panelbar");
        add_child(bar, "Label", "", "jage-grow", window.title);
        auto& close = add_child(bar, "Button", "close-" + id, "jage-button", "Close");
        close.on_click = [&s, name = id](ui::Element&) { (void)s.run("window.close", Value(Object{{"panel", Value(name)}})); };
        fill(s, card, window);
    }
}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("panel.orbit", "Orbit Model Preview", "Window", "", "sets the camera angles of a model preview in a project window or overlay", jage::editor::kOrbit, &jage::editor::read_panel, true, false, false, Runs);
JAGE_EDITOR_COMMAND("panel.read", "Read Project Window", "Window", "", "reads a project window or Scene view overlay with its tree, preview angles, commands and state", jage::editor::kReadPanel, &jage::editor::read_panel, true, false, false, Runs);
