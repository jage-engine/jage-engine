// source: own, manual 15 "Quality"
#include "jage/renderer/quality.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "jage/renderer/renderer_settings.hpp"

namespace jage::renderer {
namespace {
using core::json::Value;
using core::json::Type;

std::string text_of(const Value& value) {
    if (value.type() == Type::String) return value.as_string();
    std::string text = core::json::write_line(value);
    while (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
}
bool member(std::string_view states, std::string_view value) {
    while (!states.empty()) {
        const auto end = states.find('|');
        if (states.substr(0, end) == value) return true;
        if (end == std::string_view::npos) break;
        states.remove_prefix(end + 1);
    }
    return false;
}
bool number_in(const Value& value, double low, double high, bool integer) {
    if (!value.is_number()) return false;
    const double n = value.as_double();
    return std::isfinite(n) && n >= low && n <= high && (!integer || std::floor(n) == n);
}
void source(QualityResolution& r, std::string_view name, QualitySource layer) {
    for (auto& [key, value] : r.sources) if (key == name) { value = layer; return; }
    r.sources.emplace_back(name, layer);
}
}  // namespace

bool validate_quality_value(std::string_view name, const Value& value, std::string& error) {
    const RenderFeatureKey* key = find_render_feature_key(name);
    if (key == nullptr && name == "shadows.local") { error = "quality: shadows.local is no key; set shadows.local_resolution and shadows.local_atlas (0 folds every spot and point light)"; return false; }
    if (key == nullptr) {
        error = former_render_feature_key_issue(name);
        if (error.empty()) error = "quality: unknown key " + std::string(name);
        return false;
    }
    if (key->sw == SwitchKind::None) { error = "quality: " + std::string(name) + " has no writable switch"; return false; }
    bool valid = false;
    const auto bar = key->states.find('|'), range = bar == std::string_view::npos ? bar : key->states.find("..", bar);
    if (range != std::string_view::npos && value.is_number()) {
        // names and one range behind them: "auto|-2..0"
        const std::string low(key->states.substr(bar + 1, range - bar - 1)), high(key->states.substr(range + 2));
        valid = number_in(value, std::strtod(low.c_str(), nullptr), std::strtod(high.c_str(), nullptr), false);
    } else if (range != std::string_view::npos) {
        valid = value.type() == Type::String && value.as_string() == key->states.substr(0, bar);
    } else if (bar != std::string_view::npos) {
        valid = member(key->states, text_of(value));
        if (key->states == "false|true" || key->states == "true|false") valid = valid && value.type() == Type::Bool;
        else if (key->sw == SwitchKind::Settings) {
            const Value defaults = render_settings_to_json(RenderSettings{});
            const Value* field = defaults.find(key->setting);
            if (field != nullptr) valid = valid && (field->is_number() ? value.is_number() : field->type() == value.type());
        } else valid = valid && value.type() == Type::String;
    } else if (key->key == "shadows.level_ends") {
        ShadowLevelEnds ends;
        valid = parse_shadow_level_ends(value, ends);
    } else if (key->states == "three fractions") {
        valid = value.type() == Type::Array && value.as_array().size() == 3;
        double previous = 0;
        if (valid) for (const Value& fraction : value.as_array()) {
            valid = valid && number_in(fraction, previous, 1, false);
            previous = fraction.as_double();
        }
    } else {
        const Value defaults = render_settings_to_json(RenderSettings{});
        const Value* field = defaults.find(key->setting);
        const bool integer = field != nullptr && field->type() == Type::Int;
        double low = key->states == "float" ? -static_cast<double>(std::numeric_limits<float>::max()) : 0;
        double high = static_cast<double>(std::numeric_limits<float>::max());
        const auto dots = key->states.find("..");
        if (dots != std::string_view::npos) {
            Value lower, upper;
            core::json::ParseError parse;
            const std::string_view low_part = key->states.substr(0, dots);
            const std::string_view high_part = key->states.substr(dots + 2);
            if (!core::json::parse(low_part.substr(0, low_part.find(' ')), lower, parse) ||
                !core::json::parse(high_part.substr(0, high_part.find(' ')), upper, parse) ||
                !lower.is_number() || !upper.is_number()) {
                error = "quality: invalid state descriptor for " + std::string(name);
                return false;
            }
            low = lower.as_double(); high = upper.as_double();
            if (low > high) std::swap(low, high);
        }
        if (name == "ao.thickness") low = static_cast<double>(std::numeric_limits<float>::denorm_min());
        if (name == "hlod.switch_distance") { low = 1; high = 1.0e6; }
        if (name == "hlod.cell_size") { low = 1; high = 65536; }
        valid = number_in(value, low, high, integer);
        if (valid && name == "weather.cloud_march_steps") valid = value.as_double() == 0 || value.as_double() >= 8;
        if (valid && name == "impostors.frame_size") {
            const auto size = static_cast<std::uint32_t>(value.as_int());
            valid = (size & (size - 1)) == 0;
        }
    }
    if (!valid) {
        const std::string_view expected = name == "weather.cloud_march_steps" ? std::string_view("0, or 8 to 128") : key->states;
        error = "quality: invalid state for " + std::string(name) + "; expected " + std::string(expected);
    }
    return valid;
}

bool quality_value(std::string_view key, std::string_view text, Value& out, std::string& error) {
    core::json::ParseError parse;
    if (!core::json::parse(text, out, parse)) out = Value(text);
    return validate_quality_value(key, out, error);
}

void apply_quality_value(QualityResolution& r, const RenderFeatureKey& key, const Value& value, QualitySource layer) {
    r.keys.set(key.key, value);
    source(r, key.key, layer);
    if (key.sw == SwitchKind::Settings) {
        r.renderer.set(key.setting, value);
        source(r, key.setting, layer);
        const Value one(core::json::Object{{std::string(key.setting), value}});
        render_settings_from_json(one, r.settings, r.issues);
    } else if (key.sw == SwitchKind::FeatureList) {
        Value* features = r.renderer.find("features");
        if (features == nullptr) features = &r.renderer.set("features", Value(core::json::Array{}));
        auto& list = features->as_array();
        const auto named = [&](const Value& f) { return is_feature_entry(f, key.feature_type); };
        if (key.feature_setting.empty() && value.as_string() == "absent") {
            std::erase_if(list, named);
            return;
        }
        if (std::none_of(list.begin(), list.end(), named)) {
            if (!key.feature_setting.empty()) return;
            Value descriptor(core::json::Object{{"type", Value(key.feature_type)}});
            for (const Value& inherited : r.feature_defaults.as_array()) {
                if (named(inherited)) { descriptor = inherited; break; }
            }
            for (const RenderFeatureKey& setting : render_feature_keys()) {
                if (setting.feature_type != key.feature_type || setting.feature_setting.empty()) continue;
                if (const Value* state = r.keys.find(setting.key)) {
                    Value* settings = descriptor.find("settings");
                    if (settings == nullptr) settings = &descriptor.set("settings", Value(core::json::Object{}));
                    settings->set(setting.feature_setting, *state);
                }
            }
            list.push_back(std::move(descriptor));
        }
        // "present" wakes one entry of the type, everything else reaches all of them
        if (key.feature_setting.empty() && value.as_string() == "present") {
            const Value* drawn = listed_feature(r.renderer, key.feature_type);
            for (Value& f : list) if (&f == drawn) f.set("active", Value(true));
            return;
        }
        for (Value& f : list) {
            if (!named(f)) continue;
            if (key.feature_setting.empty()) { f.set("active", Value(false)); continue; }
            Value* settings = f.find("settings");
            if (settings == nullptr) settings = &f.set("settings", Value(core::json::Object{}));
            settings->set(key.feature_setting, value);
        }
    } else (void)apply_unnamed_value(r.settings, key.key, &value);
}

bool apply_unnamed_value(RenderSettings& settings, std::string_view key, const Value* value) {
    if (key == "environment.amortised") { settings.environment_amortised = value == nullptr || value->as_bool(); return true; }
    if (key == "weather.clouds") {
        settings.quality_clouds = value == nullptr ? std::uint8_t{255} : static_cast<std::uint8_t>(value->as_string() == "layer" ? 1 : value->as_string() == "volumetric" ? 2 : value->as_string() == "off" ? 3 : 0);
        return true;
    }
    if (key != "weather.tier" && key != "water.ocean_tier") return false;
    WaterWeatherTier tier = WaterWeatherTier::Auto;
    if (value != nullptr) (void)parse_water_weather_tier(value->as_string(), tier);
    (key == "weather.tier" ? settings.quality_weather_tier : settings.quality_ocean_tier) = value == nullptr ? std::uint8_t{255} : static_cast<std::uint8_t>(tier);
    return true;
}
}  // namespace jage::renderer
