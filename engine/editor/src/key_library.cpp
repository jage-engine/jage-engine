#include "key_presets.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/vfx/curves.hpp"
#include <algorithm>
#include <set>

namespace jage::editor {
namespace {
using ui::Element;
using core::json::Object;
using core::json::Value;
namespace vg = vfx::graph;

Element& row(Element& parent) { return add_child(parent, "VisualElement", "", "jage-keys-row"); }
Element& button(Element& parent, const std::string& id, const std::string& label) {
    return add_child(parent, "Button", id, "jage-keys-cell", label);
}
void report(Session& s, const std::string& key, const std::string& text) {
    auto& state = key_library(s);
    state.open = key;
    state.message = text;
    s.touch();
}
platform::FileDialogDesc dialog() {
    static constexpr platform::FileFilter filters[] = {{"JAGE key preset", "json"}};
    platform::FileDialogDesc desc{};
    desc.title = "JAGE key preset";
    desc.default_name = "Preset.jagekeys.json";
    desc.filters = filters;
    return desc;
}
void export_file(Session& s, const std::string& key, const Value& args) {
    auto result = s.run("keys.export", args);
    if (!result.ok) return report(s, key, result.error);
    ask_files(s, platform::FileDialogKind::Save, dialog(), [key, text = core::json::write(result.value) + "\n"](Session& to, const std::vector<std::string>& paths) {
        std::string written, error;
        report(to, key, write_guarded_output(to, "Export Key Preset", paths.front(), text, written, error, true) ? "Exported" : "Cannot write file");
    });
}
void import_from(Session& s, const std::string& key, const std::string& path) {
    std::vector<std::uint8_t> bytes;
    Value doc;
    core::json::ParseError error;
    if (!platform::read_file_bounded(path, 65536, bytes) || bytes.empty() ||
        !core::json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, doc, error))
        return report(s, key, "Expected preset JSON under 64 KiB");
    when_answered(s, s.run("keys.import", Value(Object{{"scope", Value(key_library(s).personal ? "personal" : "project")}, {"document", doc}})),
                  [key](Session& to, const CommandResult& r) { report(to, key, r.ok ? "Imported" : r.error); });
}
void import_file(Session& s, const std::string& key) {
    ask_files(s, platform::FileDialogKind::Open, dialog(), [key](Session& to, const std::vector<std::string>& paths) { import_from(to, key, paths.front()); });
}
}  // namespace

KeyCommit build_key_library(Session& s, Element& parent, const std::string& id, const vg::PortValue& value,
                            bool module, const Value& target, KeyCommit commit) {
    auto& state = key_library(s);
    const auto key = id + core::json::write_line(target);
    const auto linked = linked_preset(s, target);
    const bool open = state.open == key || state.open == id;
    const auto source = vg::port_value_json(value);
    const auto apply = [&s, key, target, commit, linked](Value args, const vg::PortValue& keys, bool link) {
        if (link || !linked.empty()) {
            args.set("target", target);
            args.set("link", Value(link));
            when_answered(s, s.run("keys.apply", args), [key](Session& to, const CommandResult& r) { report(to, r.ok ? "" : key, r.error); });
            return;
        }
        commit(keys);
        report(s, "", "");
    };
    if (!linked.empty()) {
        auto& line = row(parent);
        add_child(line, "Label", "", "jage-grow", "Linked: " + linked);
        button(line, id + "-detach", "Detach").on_click = [&s, target, key](Element&) {
            when_answered(s, s.run("keys.detach", Value(Object{{"target", target}})), [key](Session& to, const CommandResult& r) { report(to, r.ok ? "" : key, r.error); });
        };
        add_child(parent, "Label", "", "jage-dim", "Edits update all links");
        commit = [&s, linked, key](const vg::PortValue& next) {
            when_answered(s, s.run("keys.save", Value(Object{{"name", Value(linked)}, {"replace", Value(true)}, {"value", vg::port_value_json(next)}})),
                          [key](Session& to, const CommandResult& r) { if (!r.ok) report(to, key, r.error); });
        };
    }
    auto& bar = row(parent);
    button(bar, id + "-presets", open ? "Close" : "Presets").on_click = [&s, key, open](Element&) { report(s, open ? "" : key, ""); };
    button(bar, id + "-copy", "Copy").on_click = [source](Element&) { platform::set_clipboard_text(core::json::write_line(source)); };
    button(bar, id + "-paste", "Paste").on_click = [&s, key, module, kind = value.form, apply](Element&) {
        std::string text, error;
        Value raw;
        core::json::ParseError parse;
        vg::PortValue keys;
        if (!platform::clipboard_text(text) || text.size() > 65536 || !core::json::parse(text, raw, parse) ||
            !decode_keys(raw, keys, error) || keys.form != kind) return report(s, key, "No matching keys on clipboard");
        if (module && keys.curve.size() > vfx::kCurveKeys) return report(s, key, "This field holds six keys");
        apply(Value(Object{{"value", raw}}), keys, false);
    };
    if (!open) return commit;
    auto& captions = row(parent);
    add_child(captions, "Label", "", "jage-keys-cell", "Name");
    add_child(captions, "Label", "", "jage-keys-cell", "Category");
    auto& fields = row(parent);
    auto& name = add_child(fields, "TextField", id + "-name", "jage-keys-cell", state.name);
    name.set_attribute("placeholder", "Name");
    name.on_change = [&s](Element& el) { key_library(s).name = el.text(); };
    auto& category = add_child(fields, "TextField", id + "-category", "jage-keys-cell", state.category);
    category.set_attribute("placeholder", "Category");
    category.on_change = [&s](Element& el) { key_library(s).category = el.text(); };
    auto& actions = row(parent);
    auto& scope = add_child(actions, "Dropdown", id + "-scope", "jage-keys-cell");
    scope.set_attribute("choices", "Project,Personal");
    scope.set_selected_index(state.personal ? 1 : 0);
    scope.on_change = [&s](Element& e) { key_library(s).personal = e.selected_index() == 1; };
    const auto save = [&s, key, source](bool update) {
        auto& st = key_library(s);
        Value args(Object{{"scope", Value(st.personal ? "personal" : "project")}, {"name", Value(st.name)},
            {"replace", Value(update)}, {"value", source}});
        if (!st.category.empty()) args.set("category", Value(st.category));
        when_answered(s, s.run("keys.save", args), [key](Session& to, const CommandResult& r) { report(to, key, r.ok ? "Saved" : r.error); });
    };
    button(actions, id + "-save", "Save").on_click = [save](Element&) { save(false); };
    auto& tools = row(parent);
    auto& update = button(tools, id + "-update", "Update");
    update.set_attribute("tooltip", "Replace the named preset and update every linked field");
    update.on_click = [save](Element&) { save(true); };
    button(tools, id + "-import", "Import").on_click = [&s, key](Element&) { import_file(s, key); };
    button(tools, id + "-favorites", state.favorites ? "Show all" : "Favorites").on_click = [&s](Element&) {
        auto& st = key_library(s);
        st.favorites = !st.favorites;
        s.touch();
    };
    auto list = s.run("keys.list", Value(Object{}));
    if (!state.message.empty() || !list.ok) add_child(parent, "Label", "", "jage-hint", list.ok ? state.message : list.error);
    if (!list.ok) return commit;
    const auto& items = list.value.find("items")->as_array();
    std::set<std::string> groups;
    for (const auto& item : items) groups.insert(item.find("category")->as_string());
    std::vector<std::string> labels(groups.begin(), groups.end());
    std::string choices = "All categories";
    std::size_t selected = 0;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        if (labels[i] == state.filter) selected = i + 1;
        ui::append_choice(choices, labels[i]);
    }
    auto& filter = add_child(row(parent), "Dropdown", id + "-filter", "jage-keys-cell");
    filter.set_attribute("choices", choices);
    filter.set_selected_index(selected);
    filter.on_change = [&s, labels](Element& el) {
        const auto index = el.selected_index();
        key_library(s).filter = index && index <= labels.size() ? labels[index - 1] : "";
        s.touch();
    };
    int index = 0;
    for (const auto& item : items) {
        const auto group = item.find("category")->as_string();
        const auto favorite = item.find("favorite")->as_bool();
        if ((selected && group != state.filter) || (!favorite && state.favorites)) continue;
        vg::PortValue keys;
        std::string error;
        if (!decode_keys(*item.find("value"), keys, error) || keys.form != value.form) continue;
        const auto prefix = id + "-preset-" + std::to_string(index++);
        const auto library = item.find("scope")->as_string(), title = item.find("name")->as_string();
        const Value args(Object{{"name", Value(title)}, {"scope", Value(library)}});
        add_child(parent, "Label", "", "jage-dim", library + " / " + group);
        auto& line = row(parent);
        auto& select = button(line, prefix + "-name", title);
        select.set_attribute("tooltip", "Use this name and category for saving");
        select.on_click = [&s, title, library, group](Element&) {
            auto& st = key_library(s);
            st.name = title;
            st.category = group;
            st.personal = library == "personal";
            s.touch();
        };
        auto& star = add_child(line, "Button", prefix + "-star", "jage-keys-remove", favorite ? "*" : "+");
        star.set_attribute("tooltip", favorite ? "Remove favorite" : "Add favorite");
        star.on_click = [&s, key, args, favorite](Element&) {
            auto edit = args;
            edit.set("enabled", Value(!favorite));
            const auto r = s.run("keys.favorite", edit);
            report(s, key, r.error);
        };
        build_key_preview(parent, prefix + "-preview", keys, linear_gradient(module, target));
        auto& load = row(parent);
        const bool fits = !module || keys.curve.size() <= vfx::kCurveKeys;
        auto& copy = button(load, prefix + "-load", "Load copy");
        copy.set_enabled(fits);
        copy.on_click = [apply, args, keys](Element&) { apply(args, keys, false); };
        if (library == "project" && !target.is_null()) {
            auto& link = button(load, prefix + "-link", "Link");
            link.set_enabled(fits);
            link.on_click = [apply, args, keys](Element&) { apply(args, keys, true); };
        }
        button(load, prefix + "-export", "Export").on_click = [&s, key, args](Element&) { export_file(s, key, args); };
        if (!fits) add_child(parent, "Label", "", "jage-hint", "This field holds six keys");
        if (library != "project") continue;
        const auto& links = list.value.find("links")->as_array();
        const auto count = std::count_if(links.begin(), links.end(), [&](const Value& link) { return link.find("name")->as_string() == title; });
        if (!count) continue;
        button(row(parent), prefix + "-links", "Linked fields (" + std::to_string(count) + ")").on_click = [&s, title](Element&) {
            auto& current = key_library(s).managing;
            current = current == title ? "" : title;
            s.touch();
        };
        if (state.managing != title) continue;
        for (const auto& entry : links) {
            if (entry.find("name")->as_string() != title) continue;
            const auto field = *entry.find("target");
            const CommandArgs ref{field};
            const auto location = ref.str("path", ref.str("scene") + " / " + ref.str("id"));
            const auto part = ref.str("property", ref.str("field", ref.str("node") + "." + ref.str("port")));
            add_child(parent, "Label", "", "jage-dim", location).set_attribute("tooltip", core::json::write_line(field));
            button(row(parent), "", "Detach " + part).on_click = [&s, key, field](Element&) {
                when_answered(s, s.run("keys.detach", Value(Object{{"target", field}})), [key](Session& to, const CommandResult& r) { report(to, key, r.error); });
            };
        }
    }
    if (!index) add_child(parent, "Label", "", "jage-hint", "No matching presets");
    return commit;
}
}  // namespace jage::editor
