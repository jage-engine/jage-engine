#include "jage/framework/accessibility.hpp"
#include "settings_internal.hpp"
#include "jage/framework/standard_settings.hpp"

#include <limits>
#include "jage/core/file_format.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::framework {
namespace {
using namespace jage::core::json;

bool string_field(const Value& row, std::string_view name, std::string& value) {
    const auto* v = row.find(name);
    if (!v) return true;
    if (v->type() != Type::String || v->as_string().contains('\0')) return false;
    value = v->as_string();
    return true;
}

bool list(const Value& row, std::string_view name, std::vector<std::string>& values) {
    const auto* v = row.find(name);
    if (!v) return true;
    if (v->type() != Type::Array) return false;
    for (const auto& item : v->as_array()) {
        if (item.type() != Type::String || item.as_string().empty()) return false;
        values.push_back(item.as_string());
    }
    return true;
}

bool integer(const Value& row, std::string_view name, int& value) {
    const auto* v = row.find(name);
    if (!v) return true;
    if (v->type() != Type::Int || v->as_int() < std::numeric_limits<int>::min() || v->as_int() > std::numeric_limits<int>::max()) return false;
    value = static_cast<int>(v->as_int());
    return true;
}

bool decode(const Value& row, SettingDesc& d, std::string& error) {
    std::string type, apply = "live";
    if (!string_field(row, "key", d.key) || !string_field(row, "type", type) || !string_field(row, "apply", apply) ||
        !string_field(row, "group", d.group) || !string_field(row, "label", d.label) || !string_field(row, "hint", d.hint) ||
        !integer(row, "order", d.order) || !list(row, "platforms", d.platforms) || !list(row, "profiles", d.profiles) ||
        !list(row, "capabilities", d.capabilities)) return false;
    if (const auto* sim = row.find("affects_simulation")) {
        if (sim->type() != Type::Bool) return false;
        d.affects_simulation = sim->as_bool();
    }
    if (const auto* hidden = row.find("hidden")) {
        if (hidden->type() != Type::Bool) return false;
        d.hidden = hidden->as_bool();
    }
    if (apply == "confirm") d.apply = Apply::OnConfirm;
    else if (apply == "restart") d.apply = Apply::AtRestart;
    else if (apply != "live") return false;
    if (type == "range") {
        d.kind = SettingKind::Range;
        const auto* lo = row.find("min");
        const auto* hi = row.find("max");
        const auto* step = row.find("step");
        if (!lo || !hi || !step || !lo->is_number() || !hi->is_number() || !step->is_number() ||
            !string_field(row, "unit", d.unit)) return false;
        d.min = lo->as_double();
        d.max = hi->as_double();
        d.step = step->as_double();
    } else if (type == "choice") {
        d.kind = SettingKind::Choice;
        const auto* choices = row.find("choices");
        if (!choices || choices->type() != Type::Array) return false;
        for (const auto& item : choices->as_array()) {
            auto& c = d.choices.emplace_back();
            if (!string_field(item, "value", c.value) || !string_field(item, "term", c.term)) return false;
        }
    } else if (type == "binding") {
        d.kind = SettingKind::Binding;
        if (!string_field(row, "map", d.map) || !string_field(row, "action", d.action) ||
            !string_field(row, "device", d.device) || !integer(row, "slot", d.slot)) return false;
    } else if (type == "text") {
        d.kind = SettingKind::Text;
        if (!integer(row, "max_length", d.max_length)) return false;
    } else if (type != "bool") return false;
    auto read = [&](const Value& v, SettingValue& out) {
        if (d.kind == SettingKind::Bool && v.type() == Type::Bool) out = v.as_bool();
        else if (d.kind == SettingKind::Range && v.is_number()) out = v.as_double();
        else if ((d.kind == SettingKind::Choice || d.kind == SettingKind::Binding || d.kind == SettingKind::Text) && v.type() == Type::String)
            return settings_detail::parse(d, v.as_string(), out, error);
        else { error = "wrong default type"; return false; }
        return true;
    };
    const auto* initial = row.find("default");
    if (!initial || !read(*initial, d.initial)) return false;
    if (const auto* defaults = row.find("defaults")) {
        if (defaults->type() != Type::Object) return false;
        for (const auto& [profile, value] : defaults->as_object())
            if (profile.empty() || d.defaults.contains(profile) || !read(value, d.defaults[profile])) return false;
    }
    return true;
}

Value typed(const SettingDesc& d, const SettingValue& value) {
    if (auto* b = std::get_if<bool>(&value)) return *b;
    if (auto* n = std::get_if<double>(&value)) return *n;
    return setting_text(d, value);
}
}  // namespace

bool settings_product(std::string_view project, std::string& name, std::string& error) {
    using namespace jage::core::json;
    const jage::platform::ResolvedRoot root{std::string(project)};
    std::string path, text;
    Value doc;
    ParseError issue;
    if (!root.inside("project.json", path, error) || !jage::platform::read_text(path, text) || !parse(text, doc, issue))
        { error = "cannot read project.json"; return false; }
    const auto* settings = doc.find("settings");
    const auto* enabled = settings ? settings->find("framework") : nullptr;
    if (!enabled || enabled->type() != Type::Bool || !enabled->as_bool()) { error = "framework disabled"; return false; }
    const auto* player = settings->find("player");
    const auto* product = player ? player->find("product_name") : nullptr;
    if (!product || product->as_string().empty()) product = doc.find("name");
    if (!product || product->as_string().empty() || product->as_string() == "." || product->as_string() == ".." ||
        product->as_string().find_first_of("/\\:") != std::string::npos || product->as_string().contains('\0')) {
        error = "invalid product name";
        return false;
    }
    name = product->as_string();
    return true;
}

jage::core::json::Value describe(const Setting& r) {
    using namespace jage::core::json;
    const auto& d = r.desc;
    const char* type = d.kind == SettingKind::Bool ? "bool" : d.kind == SettingKind::Range ? "range" :
                       d.kind == SettingKind::Choice ? "choice" : d.kind == SettingKind::Text ? "text" : "binding";
    Value v(Object{{"key", d.key}, {"group", d.group}, {"type", type}, {"order", d.order}, {"label", d.label}, {"hint", std::string(setting_hint(r))},
                   {"default", typed(d, d.initial)}, {"value", typed(d, r.value)}, {"visible", r.visible},
                   {"apply", d.apply == Apply::Live ? "live" : d.apply == Apply::OnConfirm ? "confirm" : "restart"},
                   {"affects_simulation", d.affects_simulation}});
    if (d.enabled) {
        const bool enabled = d.enabled();
        v.set("enabled", enabled);
        if (!enabled) v.set("hint", d.key + ".inactive");
    }
    if (d.kind == SettingKind::Range) {
        v.set("min", d.min);
        v.set("max", d.max);
        v.set("step", d.step);
        v.set("unit", d.unit);
    } else if (d.kind == SettingKind::Choice) {
        Array choices;
        for (const auto& c : d.choices) {
            Value item(Object{{"value", c.value}, {"term", c.term}});
            if (const auto it = d.descriptions.find(c.value); it != d.descriptions.end()) item.set("description", it->second);
            if (const auto it = d.colors.find(c.value); it != d.colors.end()) item.set("color", it->second);
            choices.push_back(std::move(item));
        }
        v.set("choices", std::move(choices));
    } else if (d.kind == SettingKind::Binding) {
        v.set("map", d.map);
        v.set("action", d.action);
        v.set("device", d.device);
        v.set("slot", d.slot);
    } else if (d.kind == SettingKind::Text) v.set("max_length", d.max_length);
    return v;
}

bool Settings::declare(std::string_view json, std::string_view source, std::string& error) {
    using namespace jage::core::json;
    Value root;
    ParseError problem;
    if (!parse(json, root, problem)) { error = "invalid settings JSON: " + problem.message; return false; }
    const auto* format = root.find("format");
    const auto* version = root.find("version");
    const auto* items = root.find("settings");
    if (format && format->type() == Type::String && format->as_string() == "jage-settings" && jage::core::newer_format(root, "jage-settings", error)) return false;
    if (!format || format->as_string() != "jage-settings" || !version || version->type() != Type::Int ||
        version->as_int() != 1 || !items || items->type() != Type::Array) {
        error = "expected jage-settings version 1 and a settings array";
        return false;
    }
    std::vector<std::string> added;
    const bool live = loaded_;
    loaded_ = false;
    for (const auto& item : items->as_array()) {
        SettingDesc d;
        error.clear();
        if (!decode(item, d, error)) {
            error = std::string(source) + ": invalid setting " + d.key + " at index " + std::to_string(added.size()) + ": " + error;
            break;
        }
        auto key = d.key;
        if (!add(std::move(d), std::string(source), error)) break;
        added.push_back(std::move(key));
    }
    loaded_ = live;
    if (added.size() != items->as_array().size()) {
        for (const auto& key : added) entries_.erase(key);
        return false;
    }
    if (loaded_) {
        auto load_added = [&] {
            for (const auto& key : added) read(entries_.find(key)->second);
            return 0;
        };
        if (product_.empty()) load_added();
        else jage::platform::with_preferences(product_, load_added);
    }
    return true;
}

bool Settings::install(std::string_view json, std::string& error, StandardSettings* standard) {
    Settings next(profile_);
    if (standard && !standard->install(next, json, error)) return false;
    for (const auto* d : setting_registry.all())
        if (!next.add(*d, "native", error)) return false;
    if (!json.empty() && !next.declare(json, settings_path, error)) return false;
    standard_ = standard;
    previous_.clear();
    remaining_ = 0;
    entries_ = std::move(next.entries_);
    load();
    return true;
}
}  // namespace jage::framework
