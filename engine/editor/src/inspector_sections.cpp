// source: own, manual 14 "Inspector sections"
#include "editor_code.hpp"
#include "jage/editor/panels.hpp"

#include <algorithm>
#include <set>

namespace jage::editor {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string read_panel_styles(EditorCode::Section& section, const core::json::Array& styles) {
    section.styles.clear();
    for (const auto& style : styles) {
        const auto& file = style.find("name")->as_string();
        const auto& text = style.find("text")->as_string();
        auto& sheet = section.styles.emplace_back();
        std::vector<ui::StyleIssue> issues;
        if (!sheet.parse(text, issues, section.scope + "/" + file, nullptr, section.scope) || !issues.empty()) {
            if (issues.empty()) return "Cannot read " + file;
            const auto& issue = issues.front();
            return file + ":" + std::to_string(issue.line) + ":" + std::to_string(issue.column) + ": " + issue.message;
        }
    }
    return {};
}

void attach_panel_styles(ui::Element& root, const EditorCode::Section& section) {
    auto* doc = root.document();
    if (!doc || section.styles.empty()) return;
    std::vector<std::string> installed;
    for (const auto& sheet : section.styles) { doc->add_stylesheet(sheet); installed.emplace_back(sheet.name()); }
    root.on_detach_from_panel = [installed = std::move(installed)](ui::Element&, ui::Document& owner) {
        for (const auto& file : installed) owner.remove_stylesheet(file);
    };
}

namespace {
using Section = EditorCode::Section;
void add_tree(ui::Element& parent, const Value& tree) {
    auto& e = add_child(parent, tree.find("type")->as_string(), tree.find("name")->as_string(),
                        tree.find("classes")->as_string(), tree.find("text")->as_string());
    e.set_enabled(tree.find("enabled")->as_bool());
    e.set_attribute("tooltip", tree.find("tooltip")->as_string());
    for (const auto& child : tree.find("children")->as_array()) add_tree(e, child);
}

bool field_exists(const schema::Type& type, std::string_view path) {
    const auto dot = path.find('.');
    const auto field = std::ranges::find(type.fields, path.substr(0, dot), &schema::Field::name);
    if (field == type.fields.end()) return false;
    if (dot == std::string_view::npos || field->count != 1 || !field->keyed.empty()) return true;
    const auto* nested = schema::find_type(field->type);
    return nested && field_exists(*nested, path.substr(dot + 1));
}

std::string check_rows(const Session& s, const Array& rows, const schema::Type& component, std::set<std::string>& paths) {
    for (const auto& row : rows) {
        const auto& kind = row.find("kind")->as_string();
        if (kind == "group") {
            if (auto why = check_rows(s, row.find("rows")->as_array(), component, paths); !why.empty()) return why;
        } else if (kind == "button") {
            const auto& name = row.find("command")->as_string();
            const auto* c = find_editor_command(s, name);
            if (!c) {
                const auto* code = static_cast<const EditorCode*>(s.find_command_state("editor-code"));
                if (code && std::ranges::any_of(code->entries, [&](const Value& entry) {
                    return entry.find("kind")->as_string() == "command" && entry.find("name")->as_string() == name;
                })) continue;
                return "Unknown button command " + name + ". Check help.commands.";
            }
            const auto& params = *row.find("args");
            if (auto why = undeclared_params(*c, params); !why.empty()) return why;
            for (const auto& p : c->params) if (p.required && !params.find(p.name))
                return name + " needs a value for " + std::string(p.name) + ".";
        } else if (kind == "field" || kind == "hide") {
            const auto& path = row.find("path")->as_string();
            if (!field_exists(component, path)) return "No field '" + path + "' on " + std::string(component.name) + ". Check the component declaration.";
            if (!paths.emplace(path).second) return "Use each field path once. Check '" + path + "'.";
        }
    }
    return {};
}

std::string refresh(Session& s, const std::string& name, const schema::Type& type, Section& section, std::span<const scene::LocalId> selection, const Value& value) {
    const auto opened = s.active()->opened;
    const bool build = section.opened != opened || !std::ranges::equal(section.selection, selection);
    if (!build && (!section.live || section.version == s.version())) return {};
    auto& code = editor_code(s);
    auto result = code.invoke(s, "inspect", {{"name", Value(name)}, {"build", Value(build)}, {"entity", Value(selection.front().str())},
                                             {"count", Value(static_cast<std::int64_t>(selection.size()))}, {"component", value}});
    if (!result.ok) return result.error;
    auto* layout = result.value.find("section");
    if (!layout) return "No rows returned. Rebuild the editor scripts.";
    auto& rows = layout->find("rows")->as_array();
    if (build) {
        std::set<std::string> paths;
        auto why = check_rows(s, rows, type, paths);
        if (why.empty()) why = read_panel_styles(section, layout->find("styles")->as_array());
        if (!why.empty()) {
            (void)code.invoke(s, "reject", {{"name", Value(name)}, {"reason", Value(why)}});
            return why;
        }
        section.selection.assign(selection.begin(), selection.end());
        section.opened = opened;
        section.paths.assign(paths.begin(), paths.end());
        section.live = layout->find("live")->as_bool();
    }
    section.rows = std::move(rows);
    section.version = s.version();
    return {};
}

struct Card {
    Session& s;
    ui::Element& card;
    std::string prefix, scope;
    std::size_t next = 0;

    void place(ui::Element& parent, Array& rows) {
        for (auto it = rows.begin(); it != rows.end();) {
            const auto& kind = it->find("kind")->as_string();
            const auto key = scope + "-" + std::to_string(++next);
            if (kind == "group") {
                auto& group = add_child(parent, "VisualElement", key, "jage-struct");
                add_child(group, "Label", "", "jage-struct__title", it->find("text")->as_string());
                place(group, it->find("rows")->as_array());
            } else if (kind == "button") {
                auto& button = add_child(parent, "Button", key, "jage-button", it->find("text")->as_string());
                const auto command = it->find("command")->as_string();
                const auto* target = find_editor_command(s, command);
                std::string why = target ? command_refusal(s, *target) : "Enable " + command + " in the Profiler.";
                if (target && target->extension) for (const auto& entry : editor_code(s).entries)
                    if (entry.find("name")->as_string() == command && entry.find("state")->as_string() == "faulted")
                        why = command + " failed. Fix the script and rebuild.";
                button.set_enabled(why.empty());
                button.set_attribute("tooltip", why.empty() ? command : why);
                it->set("enabled", Value(why.empty()));
                if (!why.empty()) it->set("reason", Value(why));
                button.on_click = [session = &s, command, args = *it->find("args")](ui::Element&) { (void)session->run(command, args); };
            } else if (kind == "element") {
                add_tree(parent, *it->find("tree"));
            } else if (kind == "field" || kind == "hide") {
                auto* field = card.find(prefix + it->find("path")->as_string());
                if (field && field->parent()) {
                    auto held = field->parent()->remove(field);
                    if (kind == "field" && held) parent.add(std::move(held));
                }
                if (!field || kind == "hide") { it = rows.erase(it); continue; }
            } else {
                add_child(parent, "Label", key, kind == "error" ? "jage-palette-error" : "jage-hint", it->find("text")->as_string());
            }
            ++it;
        }
    }
};
}  // namespace

void build_inspector_sections(Session& s, ui::Element& card, std::string_view type, const Value& value,
                              std::span<const scene::LocalId> selection, Array* sections) {
    if (!s.active() || selection.empty() || !s.extensions_allowed()) return;
    auto& code = editor_code(s);
    if (code.entries.empty()) return;
    std::vector<std::pair<std::string, std::string>> names;
    for (const auto& entry : code.entries) {
        if (entry.find("kind")->as_string() == "inspector" && entry.find("target")->as_string() == type && entry.find("state")->as_string() != "disabled")
            names.emplace_back(entry.find("name")->as_string(), entry.find("fault")->as_string());
    }
    if (names.empty()) return;
    const auto* component = schema::find_type(type);
    if (!component) return;
    std::set<std::string_view> placed;
    for (auto& [name, fault] : names) {
        auto& section = code.sections[name];
        if (section.scope.empty()) section.scope = "inspector-section-" + std::to_string(scripting::name_id(name));
        if (fault.empty()) {
            fault = refresh(s, name, *component, section, selection, value);
            if (fault.empty()) {
                for (const auto& path : section.paths) if (placed.contains(path)) {
                    fault = "Another section already uses '" + path + "'. Place the field in only one section.";
                    (void)code.invoke(s, "reject", {{"name", Value(name)}, {"reason", Value(fault)}});
                    break;
                }
                if (fault.empty()) placed.insert(section.paths.begin(), section.paths.end());
            }
            if (!fault.empty()) for (const auto& entry : code.entries)
                if (entry.find("name")->as_string() == name && entry.find("state")->as_string() == "faulted") fault = entry.find("fault")->as_string();
        }
        auto& root = add_child(card, "VisualElement", "section-" + name, section.scope);
        Array rows;
        if (!fault.empty()) {
            rows.emplace_back(Object{{"kind", Value("error")}, {"text", Value(name + ": " + fault.substr(0, fault.find('\n')))}});
        } else {
            rows = section.rows;
            attach_panel_styles(root, section);
        }
        Card{s, card, "field-" + std::string(type) + "-", section.scope}.place(root, rows);
        if (sections) sections->emplace_back(Object{{"name", Value(name)}, {"rows", Value(std::move(rows))}});
    }
}
}  // namespace jage::editor
