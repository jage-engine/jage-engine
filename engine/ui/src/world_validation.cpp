#include "jage/ui/world.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include "jage/assets/assets.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/validation.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/panel_settings.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::ui {
namespace {
using core::json::Value;
using Faults = std::map<std::string, std::string>;

std::string field(const Value& value, std::string_view key) {
    const auto* v = value.find(key);
    return v ? v->as_string() : std::string{};
}

bool font_file(std::string_view path) {
    const auto ext = platform::extension(path);
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    return std::ranges::equal(ext, std::string_view(".ttf"), {}, lower) || std::ranges::equal(ext, std::string_view(".otf"), {}, lower);
}

struct References {
    const scene::Project& project;
    assets::Manifest manifest;
    std::set<std::string, std::less<>> families{"system-ui", std::string(kSystemFamily)};
    LabelOptions options;
    std::map<std::pair<std::string, std::string>, Faults> labels;
    std::map<std::tuple<std::string, std::string, std::string>, Faults> panels;

    explicit References(const scene::Project& p) : project(p) {
        const auto* ui = project.settings().find("ui");
        const auto* world = ui ? ui->find("world") : nullptr;
        std::vector<std::string> issues;
        read_label_options(options, world ? world->find("labels") : nullptr, issues);
        for (const auto& face : default_faces()) families.emplace(face.family);
        std::string path, error;
        if (!assets::manifest_file(*project.resolved_root(), path, error) || !manifest.load(path)) return;
        for (const auto& entry : manifest.entries()) if (!entry.missing && font_file(entry.path)) {
            const auto name = platform::file_name(entry.path);
            families.emplace(name.substr(0, name.size() - 4));
        }
    }

    std::string path_of(const std::string& id) const {
        const auto* entry = manifest.find(manifest.resolve(assets::AssetId::parse(id)));
        return entry && !entry->missing ? entry->path : std::string{};
    }

    bool read(std::string_view path, std::string& out) const {
        std::string file, error;
        return !path.empty() && assets::project_file(*project.resolved_root(), path, file, error) && platform::read_text(file, out);
    }

    // Follow the cascade so an unused template or a selector for another class cannot blame this entity.
    void check_styles(Document& doc, Element& root, Faults& errors, const std::string& markup, const std::string& sheet,
                      const std::set<std::string>& aliases = {}) const {
        root.visit([&](Element& e) {
            for (auto* a = &e; a; a = a->parent()) if (a->type() == "Template") return;
            doc.compute_style(e, e.parent() ? &e.parent()->style() : nullptr);
            const auto& family = e.style().font_family;
            if (family.empty() || families.contains(family) || aliases.contains(family)) return;
            if (&e != &root && e.parent() && e.parent()->style().font_family == family) return;
            std::string source = markup;
            const auto sets_family = [](const Declaration& d) { return d.property == "font-family"; };
            if (!std::ranges::any_of(e.inline_style(), sets_family)) {
                for (const auto& m : e.style_matches()) if (m.rule && std::ranges::any_of(m.rule->declarations, sets_family))
                    source = m.sheet + 1 == doc.stylesheets().size() && !sheet.empty() ? sheet : markup;
            }
            errors.emplace(family, source);
        });
    }

    const Faults& label(const Value& data) {
        const auto name = field(data, "template_name"), css = field(data, "style_class");
        auto [it, fresh] = labels.try_emplace(std::pair{name, css});
        auto& errors = it->second;
        if (!fresh) return errors;
        Document doc;
        if (!options.markup.empty()) (void)doc.load_markup(options.markup);
        const auto* pattern = doc.find(name.empty() ? "jage-label" : name);
        ElementPtr instance;
        if (pattern && pattern->type() == "Template" && pattern->child_count() == 1) {
            std::unordered_map<const Element*, Element*> copies;
            instance = pattern->child(0)->clone(copies);
        } else {
            if (!name.empty()) errors.emplace("", "template_name");
            instance = make_element("Label");
            instance->add_class("jage-label");
        }
        if (!css.empty()) instance->add_class(css);
        auto& root = doc.root().add(std::move(instance));
        if (!options.style.empty()) (void)doc.add_stylesheet(options.style);
        doc.compute_style(doc.root(), nullptr);
        check_styles(doc, root, errors, "template_name", "style_class");
        return errors;
    }

    const Faults& panel(const Value& data, bool attached) {
        const std::string sheet = attached ? "stylesheet" : "style";
        const auto markup = path_of(field(data, "markup")), style = path_of(field(data, sheet)), settings = path_of(field(data, "panel_settings"));
        auto [it, fresh] = panels.try_emplace(std::tuple{markup, style, settings});
        auto& errors = it->second;
        if (!fresh) return errors;
        Document doc;
        std::string source, error;
        std::set<std::string> aliases;
        PanelSettingsFile config;
        if (read(settings, source) && read_panel_settings(source, config, error)) {
            for (const auto& font : config.fonts) if (!font.family.empty()) aliases.insert(font.family);
            UiThemeFile theme;
            if (read(path_of(config.theme), source) && read_ui_theme(source, theme, error))
                for (const auto& file : theme.stylesheets) if (read(file, source)) (void)doc.add_stylesheet(source, file);
        }
        if (read(markup, source)) {
            (void)doc.load_markup(source, markup, [&](std::string_view src, std::string& out) {
                return read(style_src_path(platform::parent_path(markup), src), out);
            });
        }
        const bool extra = read(style, source) && doc.add_stylesheet(source, style);
        check_styles(doc, doc.root(), errors, "markup", extra ? "style" : "");
        return errors;
    }
};
}  // namespace

scene::CheckDocument world_ui_check(const scene::Project& project) {
    return [&project, refs = std::shared_ptr<References>{}](const scene::Document& doc, std::vector<scene::Issue>& issues) mutable {
        for (const auto id : doc.all()) {
            const auto* e = doc.find(id);
            if (!e) continue;
            for (const auto& [type, data] : e->components) {
                if (type != "WorldText" && type != "WorldLabel" && type != "WorldPanel") continue;
                if (!refs) refs = std::make_shared<References>(project);
                const auto attached = e->components.find("UiDocument");
                const bool use_document = type == "WorldPanel" && attached != e->components.end();
                const auto report = [&](const std::string& key, const std::string& family) {
                    const bool missing = family.empty();
                    const auto message = missing ? "Define template '" + field(data, key) + "' with one root in ui.world.labels.markup or clear template_name."
                        : "Unknown font family '" + family + "'. Choose a project font or add its .ttf or .otf file to assets.";
                    const auto owner = use_document ? "UiDocument" : type;
                    const auto path = use_document && key == "style" ? "stylesheet" : key;
                    issues.push_back(scene::object_issue(e->stable, {std::string(doc.directory()), e->name, owner, path,
                        missing ? "a label template" : "a project font family", message}));
                };
                if (type == "WorldText") {
                    const auto family = field(data, "font_family");
                    if (!family.empty() && !refs->families.contains(family)) report("font_family", family);
                } else {
                    const auto& errors = type == "WorldLabel" ? refs->label(data) : refs->panel(use_document ? attached->second : data, use_document);
                    for (const auto& [family, key] : errors) report(key, family);
                }
            }
        }
    };
}
}  // namespace jage::ui
