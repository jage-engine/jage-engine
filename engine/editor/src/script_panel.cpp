// Scripting UX: source files, the new-script prompt, open in the code editor, read-only viewer, language server diagnostics.
#include <algorithm>

#include "jage/editor/asset_files.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/lsp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/ui/choices.hpp"
#include "script_reload.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

class ScriptPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "script"; }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        for (const ScriptKind& kind : script_kinds(s.cpp_scripts)) { const std::string k(kind.id); ui::Element& b = add_child(bar, "Button", "script-new-" + k, "", kind.button); b.on_click = [&s, k, this](ui::Element&) { prompt_.open(s, k); dirty = true; }; }
        ui::Element& open = add_child(bar, "Button", "script-open", "", "Open in Code Editor");
        open.set_enabled(!selected_.empty());
        open.on_click = [&s, this](ui::Element&) { (void)s.run("script.open", obj({{"file", Value(selected_)}, {"line", Value(static_cast<std::int64_t>(line_))}})); };
        ui::Element& ide = add_child(bar, "Dropdown", "script-ide", "");
        std::string choices;
        for (const std::string_view c : kIdeChoices) ui::append_choice(choices, ide_display_name(c));
        ide.set_attribute("choices", choices);
        ide.set_attribute("tooltip", "The code editor scripts open in");
        for (std::size_t i = 0; i < std::size(kIdeChoices); ++i) if (s.ide == kIdeChoices[i]) ide.set_selected_index(i);
        ide.on_change = [&s](ui::Element& e) { if (e.selected_index() < std::size(kIdeChoices)) (void)s.run("script.ide", obj({{"ide", Value(std::string(kIdeChoices[e.selected_index()]))}})); };
        ui::Element& lsp = add_child(bar, "Toggle", "script-lsp", "", "Language server");
        lsp.set_checked(s.language_server() != nullptr && s.language_server()->running());
        lsp.on_change = [&s, this](ui::Element& e) { std::string error; if (e.checked()) { if (!s.start_language_server(error)) s.log(core::Severity::Warning, "script", error); } else s.stop_language_server(); dirty = true; };
        if (s.has_project() && prompt_.active()) prompt_.build(s, root, [this] { dirty = true; }, [this](const std::string& path) { selected_ = path; line_ = 1; dirty = true; });
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        auto& actions = add_child(root, "VisualElement", "script-play-actions", "jage-toolbar");
        auto& reload = add_child(actions, "Button", "script-reload", "", "Reload Scripts");
        const auto count = count_ = reloadable(s);
        playing_ = s.playing();
        reload.set_enabled(count != 0);
        reload.set_attribute("tooltip", "Reload compiled code in Play without restarting the scene");
        reload.on_click = [&s](ui::Element&) { (void)s.run("script.reload"); };
        const std::string hint = !playing_ ? "Available in Play" : count == 0 ? "No reloadable scripts" : std::to_string(count) + (count == 1 ? " loaded unit" : " loaded units");
        add_child(actions, "Label", "script-reload-hint", "jage-dim", hint);
        ui::Element& body = add_child(root, "VisualElement", "", "jage-row jage-grow");
        ui::Element& files = add_child(body, "ScrollView", "script-files", "jage-folders");
        std::vector<platform::FileInfo> entries;
        const std::string dir = platform::join(s.project_folder(), "source");
        (void)platform::list_directory(dir, entries);
        for (const platform::FileInfo& f : entries) {
            if (f.directory) continue;
            const std::string full = platform::join(dir, f.name);
            ui::Element& row = add_child(files, "Label", "script-file-" + f.name, selected_ == full ? "jage-row jage-row--selected" : "jage-row", f.name);
            row.set_picking(true);
            row.on_click = [this, full, &s](ui::Element&) {
                if (clicks_.click(full)) { (void)s.run("script.open", obj({{"file", Value(full)}, {"line", Value(static_cast<std::int64_t>(selected_ == full ? line_ : 1))}})); return; }
                selected_ = full; line_ = 1; dirty = true;
                if (LanguageServer* l = s.language_server()) l->open_document(full);
            };
        }
        ui::Element& view = add_child(body, "ScrollView", "script-view", "jage-grow jage-code");
        std::string text;
        if (!selected_.empty() && platform::read_text(selected_, text)) {
            std::size_t start = 0;
            int n = 1;
            while (start <= text.size()) {
                std::size_t end = text.find('\n', start);
                if (end == std::string::npos) end = text.size();
                ui::Element& line = add_child(view, "Label", "", n == line_ ? "jage-code__line jage-code__line--current" : "jage-code__line", std::to_string(n) + "  " + text.substr(start, end - start));
                line.set_picking(true);
                const int ln = n;
                line.on_click = [this, ln](ui::Element&) { line_ = ln; dirty = true; };
                ++n;
                if (end == text.size()) break;
                start = end + 1;
            }
        } else add_child(view, "Label", "", "jage-hint", "select a file");
        if (LanguageServer* l = s.language_server()) {
            ui::Element& diags = add_child(root, "ScrollView", "script-diagnostics", "jage-diagnostics");
            for (const LspDiagnostic& d : l->diagnostics(selected_)) { ui::Element& row = add_child(diags, "VisualElement", "", d.severity <= 1 ? "jage-row jage-console--error" : "jage-row jage-console--warning"); add_child(row, "Label", "", "jage-grow", std::to_string(d.line) + ": " + d.message); const int ln = d.line; row.set_picking(true); row.on_click = [this, ln](ui::Element&) { line_ = ln; dirty = true; }; }
            if (l->diagnostics(selected_).empty()) add_child(diags, "Label", "", "jage-hint", l->running() ? "no diagnostics" : "language server not running");
        }
    }
    void tick(Session& s, ui::Element&, float) override {
        if (LanguageServer* l = s.language_server()) { if (l->poll()) dirty = true; }
        if (s.playing() != playing_ || (playing_ && count_ != reloadable(s))) dirty = true;
    }
private:
    static std::size_t reloadable(Session& s) {
        const auto* host = s.scripts();
        if (host == nullptr) return 0;
        std::size_t count = 0;
        for (const auto& u : host->units()) if (can_reload_script(u)) ++count;
        return count;
    }
    std::size_t count_ = 0;
    bool playing_ = false;
    std::string selected_;
    int line_ = 1;
    NewScriptPrompt prompt_;
    DoubleClick clicks_;
};
}  // namespace

void NewScriptPrompt::open(Session& s, std::string_view kind) {
    kind_ = std::string(kind);
    name_.clear();
    ++opened_;
    (void)s;
}

void NewScriptPrompt::create(Session& s, const std::function<void()>& changed, const std::function<void(const std::string&)>& created) {
    when_answered(s, s.run("script.new", obj({{"kind", Value(kind_)}, {"name", Value(name_)}})), [this, changed, created](Session& to, const CommandResult& r) {
        if (!r.ok) return;
        const std::string path = r.value.find("path")->as_string();
        if (open_after_ && kind_ != "graph") (void)to.run("script.open", obj({{"file", Value(path)}, {"line", Value(std::int64_t{1})}}));
        kind_.clear();
        if (created) created(path);
        changed();
    });
}

void NewScriptPrompt::build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created) {
    if (!active()) return;
    const std::string source = platform::join(s.project_folder(), "source");
    const ScriptNames* const scripts = scripts_.now(s, source, std::to_string(opened_), [source] { return read_script_names(source); }, changed);
    if (scripts != nullptr && name_.empty() && named_ != opened_) name_ = free_script_name(*scripts);
    if (scripts != nullptr) named_ = opened_;
    std::string problem = scripts == nullptr && name_.empty() ? std::string() : script_name_error(name_);
    if (problem.empty() && scripts != nullptr) problem = script_name_clash(name_, *scripts, engine_type_names());
    ui::Element& box = add_child(parent, "VisualElement", "script-prompt", "jage-component");
    add_child(box, "Label", "", "jage-title", kind_ == "cs" ? "New C# script" : kind_ == "cpp" ? "New C++ module" : "New script graph");
    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
    add_child(row, "Label", "", "", "Name");
    ui::Element& field = add_child(row, "TextField", "script-name", "jage-grow", name_);
    field.on_text_changed = [this, changed](ui::Element& e) { name_ = e.text(); changed(); };
    field.on_confirm = [this, &s, changed, created](ui::Element&) { if (scripts_.shown() != nullptr) create(s, changed, created); };
    field.on_navigation = [this, changed](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) { n.prevented = true; close(); changed(); } };
    add_child(box, "Label", "script-name-problem", problem.empty() ? "jage-dim" : "jage-console--error", scripts == nullptr ? std::string("Reading the project's scripts") : problem.empty() ? "source/" + name_ + (kind_ == "graph" ? ".graph.json" : "." + kind_) : problem);
    ui::Element& actions = add_child(box, "VisualElement", "", "jage-toolbar");
    if (kind_ != "graph") {
        ui::Element& after = add_child(actions, "Toggle", "script-open-after", "", "Open in code editor");
        after.set_checked(open_after_);
        after.on_change = [this](ui::Element& e) { open_after_ = e.checked(); };
    }
    ui::Element& ok = add_child(actions, "Button", "script-create", "", "Create");
    ok.set_enabled(problem.empty() && scripts != nullptr);
    ok.on_click = [this, &s, changed, created](ui::Element&) { create(s, changed, created); };
    ui::Element& cancel = add_child(actions, "Button", "script-cancel", "", "Cancel");
    cancel.on_click = [this, changed](ui::Element&) { close(); changed(); };
}

bool DoubleClick::click(std::string_view k, int clicks) {
    const std::int64_t now = platform::monotonic_ns();
    const bool twice = key == k && at_ns != 0 && (clicks == 2 || now - at_ns < 500'000'000);
    key = std::string(k);
    at_ns = twice ? 0 : now;
    return twice;
}

std::unique_ptr<Panel> make_script_panel() { return std::make_unique<ScriptPanel>(); }

}  // namespace jage::editor
