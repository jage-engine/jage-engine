#include "jage/editor/renderer_features.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "edit_step.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

renderer::QualityResolution resolved(Session& s) {
    renderer::QualityRequest q;
    q.project_settings = &s.project()->settings();
    return renderer::resolve_quality(q);
}

void add_feature_button(Session& s, ui::Element& row, std::string_view type) {
    ui::Element& add = add_child(row, "Button", "add-feature-" + std::string(type), "jage-row__button", "Add " + std::string(type));
    add.set_attribute("tooltip", "Adds the renderer feature to settings.renderer.features of project.json");
    add.on_click = [&s, type = std::string(type)](ui::Element&) {
        if (const CommandResult r = s.run("renderer_features.add", Value(Object{{"type", Value(type)}})); !r.ok) s.log(core::Severity::Warning, "editor", r.error);
    };
}

Value features_value(Session& s) {
    Array listed, types, open;
    const Value project = renderer::project_renderer_json(s.project()->settings(), nullptr);
    if (const Value* list = project.find("features"); list != nullptr && list->type() == Type::Array)
        for (const Value& f : list->as_array())
            if (const Value* t = f.find("type"); t != nullptr) listed.push_back(*t);
    for (const std::string& t : renderer::feature_types())
        if (renderer::feature_type_name(t) == t) types.emplace_back(t);
    const renderer::QualityResolution r = resolved(s);
    for (const renderer::UnlistedFeature& u : renderer::settings_without_feature(r))
        open.emplace_back(Object{{"setting", Value(renderer::unlisted_setting_name(u))}, {"state", Value(u.state)}, {"feature", Value(u.type)}, {"chosen", Value(u.chosen)},
                                 {"text", Value(renderer::unlisted_feature_text(u))}});
    return Value(Object{{"list", Value(renderer::feature_list_path(r))}, {"tier", Value(r.tier)}, {"features", Value(std::move(listed))}, {"types", Value(std::move(types))}, {"unlisted", Value(std::move(open))}});
}

CommandResult features_list(Session& s, const CommandArgs&) { return CommandResult::success(features_value(s)); }

CommandResult features_add(Session& s, const CommandArgs& a) {
    const std::string type(renderer::feature_type_name(a.str("type")));
    const Value entry(Object{{"type", Value(type)}});
    std::string error;
    if (renderer::make_feature(entry, s.project_folder(), error) == nullptr) return CommandResult::fail("type: " + error);
    EditStep step(s, "Add Renderer Feature");  // a refusal below gives the settings back
    Value& settings = step.project();  // with what somebody else wrote to project.json since
    const renderer::QualityResolution now = resolved(s);
    if (renderer::listed_feature(now.renderer, type) != nullptr) return CommandResult::fail(renderer::feature_list_path(now) + " lists " + type + " already");
    const Value before = settings.find("renderer") != nullptr ? *settings.find("renderer") : Value();
    if (before.type() != Type::Null && before.type() != Type::Object) return CommandResult::fail("settings.renderer of project.json is no object");
    const bool listed = renderer::listed_feature(before, type) != nullptr;
    if (!listed) {
        Value after = before.type() == Type::Object ? before : Value(Object{});
        Value* list = after.find("features");
        if (list == nullptr) list = &after.set("features", Value(Array{}));
        if (list->type() != Type::Array) return CommandResult::fail("settings.renderer.features of project.json is no array");
        list->as_array().push_back(entry);
        settings.set("renderer", std::move(after));
    }
    if (const std::string path = renderer::feature_list_path(resolved(s)); path != renderer::kProjectFeatureList)
        return CommandResult::fail(path + " replaces settings.renderer.features, so an entry there would do nothing: add " + type + " to that list");
    if (listed) return CommandResult::fail("settings.renderer.features lists " + type + " already");
    if (!step.done(error)) return CommandResult::fail(error);
    s.renderer_features_changed();
    s.touch("project");
    Value v = features_value(s);
    v.set("save", s.project_save_result());
    return CommandResult::success(std::move(v));
}

// One line of a box or card: the reason, and the button where an entry in the project's own list is the cure.
void add_reason(Session& s, ui::Element& row, std::string_view look, const std::string& reason, std::string_view type, bool cured_here) {
    add_child(row, "Label", "", look, reason);
    if (cured_here) add_feature_button(s, row, type);
}

constexpr CommandParam kNone[] = {{"", "", ""}};
constexpr CommandParam kAdd[] = {{"type", "string", "the feature's type: one of `types` of renderer_features.list that needs no settings of its own", true}};
}  // namespace

std::uint32_t project_triangle_budget(Session& s) {
    const auto* renderer = s.project()->settings().find("renderer");
    const auto* limit = renderer != nullptr ? renderer->find("triangle_budget") : nullptr;
    return limit != nullptr && limit->is_number() ? static_cast<std::uint32_t>(std::clamp(limit->as_double(), 0.0, 2147483647.0)) : 0u;
}

void add_renderer_feature_settings(Session& s, ui::Element& root) {
    const std::vector<renderer::UnlistedFeature> rows = renderer::settings_without_feature(resolved(s));
    if (rows.empty()) return;
    ui::Element& box = add_child(root, "VisualElement", "settings-renderer-features", "jage-component");
    ui::Element& title = add_child(box, "VisualElement", "", "jage-component__title");
    add_child(title, "Label", "", "jage-grow jage-title", "Renderer Features");
    for (const renderer::UnlistedFeature& u : rows) {
        const std::string name(renderer::unlisted_setting_name(u));
        ui::Element& row = add_child(box, "VisualElement", "unlisted-" + name, "jage-row");
        add_child(row, "Label", "", "jage-dim", name + ": " + u.state);
        add_reason(s, row, u.chosen ? "jage-grow jage-console--warning" : "jage-grow", "does nothing: " + u.list + " lists no " + std::string(u.type), u.type, u.list == renderer::kProjectFeatureList);
    }
}

void add_feature_notice(Session& s, ui::Element& card, std::string_view type, std::string_view what, std::string_view key) {
    if (s.project() == nullptr) return;
    const renderer::QualityResolution r = resolved(s);
    const std::string list = renderer::feature_list_path(r);
    const Value* entry = renderer::listed_feature(r.renderer, type);
    const auto setting = std::find_if(r.features.begin(), r.features.end(), [&](const renderer::ResolvedFeature& f) { return f.key->key == key; });
    std::string why;
    bool cured_here = false;
    if (setting != r.features.end() && setting->state.state == setting->key->off)
        why = std::string(setting->key->setting.empty() ? setting->key->key : setting->key->setting) + " is " + setting->state.state + " in the tier " + r.tier + " (" + setting->state.reason + ")";
    else if (entry == nullptr) { why = list + " lists no " + std::string(type); cured_here = list == renderer::kProjectFeatureList; }
    else if (!renderer::feature_entry_active(*entry)) why = list + " has " + std::string(type) + " with \"active\": false";
    if (why.empty()) return;
    ui::Element& row = add_child(card, "VisualElement", "unlisted-" + std::string(type), "jage-row");
    add_reason(s, row, "jage-grow jage-console--warning", std::string(what) + ": " + why, type, cured_here);
}

JAGE_EDITOR_COMMAND("renderer_features.list", "List Renderer Features", "Edit", "", "the renderer features the project draws with, the list they come from (`list`: settings.renderer.features, or the tier's own that replaces it), the types there are, and in `unlisted` each setting that is on while the feature it acts through is not listed", kNone, &features_list, true, false, false, None);
JAGE_EDITOR_COMMAND("renderer_features.add", "Add Renderer Feature", "Edit", "", "adds a renderer feature with its default settings to settings.renderer.features of project.json; refused where the tier's own list replaces that one; one undo step", kAdd, &features_add, true, false, true, None);

}  // namespace jage::editor
