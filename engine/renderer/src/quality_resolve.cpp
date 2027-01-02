// source: own, manual 15 "Resolution order"
#include "jage/renderer/quality.hpp"

#include <algorithm>

#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {
using core::json::Object;
using core::json::Value;

std::string value_text(const Value& v) {
    if (v.type() == core::json::Type::String) return v.as_string();
    std::string s = core::json::write_line(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

// The method a legacy "fxaa" flag means over the method below it: true fxaa, false any method but fxaa.
std::string fxaa_alias_method(bool on, std::string_view below) { return on ? "fxaa" : below == "fxaa" ? "none" : std::string(below); }

// A layer's legacy "fxaa" as "aa_method" where the layer sets none, over the method `below` it: one key, one source.
Value normalized_layer(const Value& layer, std::string_view below) {
    const Value* fxaa = layer.find("fxaa");
    if (fxaa == nullptr || fxaa->type() != core::json::Type::Bool || layer.find("aa_method") != nullptr) return layer;
    Object out;
    for (const auto& [k, v] : layer.as_object()) out.emplace_back(k == "fxaa" ? std::string("aa_method") : k, k == "fxaa" ? Value(fxaa_alias_method(v.as_bool(), below)) : v);
    return Value(std::move(out));
}

std::string merged_method(const Object& merged) {
    for (const auto& [k, v] : merged) if (k == "aa_method" && v.type() == core::json::Type::String) return v.as_string();
    return "none";
}

void merge(Object& merged, std::vector<std::pair<std::string, QualitySource>>& sources, const Value* raw, QualitySource source) {
    if (raw == nullptr || raw->type() != core::json::Type::Object) return;
    const Value normal = normalized_layer(*raw, merged_method(merged));
    const Value* layer = &normal;
    for (const auto& [k, v] : layer->as_object()) {
        bool replaced = false;
        for (auto& [mk, mv] : merged) if (mk == k) { mv = v; replaced = true; }
        if (!replaced) merged.emplace_back(k, v);
        bool tracked = false;
        for (auto& [sk, sv] : sources) if (sk == k) { sv = source; tracked = true; }
        if (!tracked) sources.emplace_back(k, source);
    }
}

void set_source(QualityResolution& r, std::string_view key, QualitySource s) {
    for (auto& [k, v] : r.sources) if (k == key) { v = s; return; }
    r.sources.emplace_back(std::string(key), s);
}

}  // namespace

QualityResolution resolve_quality(const QualityRequest& q) {
    QualityResolution r;
    const Value empty(Object{});
    const Value& project = q.project_settings != nullptr ? *q.project_settings : empty;
    const QualityTier tier = resolve_quality_tier(project, q.profile_settings, q.profile, q.family, q.tier, q.software_tier);
    r.tier = tier.name;
    static constexpr QualitySource kTierSource[] = {QualitySource::CommandLine, QualitySource::Profile, QualitySource::Family, QualitySource::EngineProfile, QualitySource::Project, QualitySource::Default, QualitySource::Capability};
    r.tier_source = kTierSource[static_cast<int>(tier.source)];
    const std::vector<std::string> names = quality_tier_names(project, q.profile_settings);
    if (std::find(names.begin(), names.end(), r.tier) == names.end()) r.issues.push_back("quality: --tier takes one of the profile's tiers: " + [&] { std::string l; for (const std::string& n : names) l += (l.empty() ? "" : ", ") + n; return l; }());
    for (std::string& i : quality_issues(project, q.profile_settings)) r.issues.push_back(std::move(i));
    for (std::string& i : quality_notes(project, q.profile_settings)) r.issues.push_back(std::move(i));
    Object merged;
    static constexpr QualitySource kLayerSource[] = {QualitySource::Tier, QualitySource::Project, QualitySource::ProjectTier, QualitySource::Profile, QualitySource::ProfileTier};
    const std::vector<RendererLayerKeys> layers = renderer_layers(project, q.profile_settings, r.tier);
    for (const RendererLayerKeys& layer : layers) merge(merged, r.sources, &layer.keys, kLayerSource[static_cast<int>(layer.layer)]);
    r.renderer = Value(std::move(merged));
    if (const Value* features = r.renderer.find("features")) r.feature_defaults = *features;
    render_settings_from_json(r.renderer, r.settings, r.issues);
    const bool authored_low_forms = r.settings.low_forms;
    const bool ships_upscaler = r.settings.upscaler != UpscalerBackend::None;
    // the layers over the tier's: game code, the player's unlocked choices, the command line
    auto layer = [&](const Value* keys, QualitySource source) {
        if (keys == nullptr || keys->type() != core::json::Type::Object) return;
        for (const auto& [name, value] : keys->as_object()) {
            const RenderFeatureKey* key = find_render_feature_key(name);
            const std::string_view now = key != nullptr ? key->key : std::string_view(name);
            // aa.fxaa is aa.method's alias: its lock, its same-layer rival and the key it sets are aa.method's
            const bool alias = now == "aa.fxaa";
            const std::string_view target = alias ? std::string_view("aa.method") : now;
            if (source == QualitySource::Player && (std::find(q.locked_keys.begin(), q.locked_keys.end(), now) != q.locked_keys.end() ||
                                                    std::find(q.locked_keys.begin(), q.locked_keys.end(), target) != q.locked_keys.end())) continue;
            std::string error;
            if (!validate_quality_value(name, value, error)) { r.issues.push_back(error); continue; }
            if (now != name) r.issues.push_back(former_render_feature_key_issue(name));
            if (now != name && keys->find(now) != nullptr) continue;  // the new name in the same layer wins
            if (alias && keys->find("aa.method") != nullptr) continue;
            if (alias) {
                const Value method(fxaa_alias_method(value.as_bool(), r.settings.aa_method == AaMethod::Fxaa ? "fxaa" : r.settings.aa_method == AaMethod::Temporal ? "temporal" : "none"));
                apply_quality_value(r, *find_render_feature_key("aa.method"), method, source);
                continue;
            }
            apply_quality_value(r, *key, value, source);
        }
    };
    layer(q.game_keys, QualitySource::Game);
    layer(q.player_keys, QualitySource::Player);
    layer(q.command_keys, QualitySource::CommandLine);
    if (q.command_renderer != nullptr && q.command_renderer->type() == core::json::Type::Object) {
        const Value command = normalized_layer(*q.command_renderer, r.settings.aa_method == AaMethod::Fxaa ? "fxaa" : r.settings.aa_method == AaMethod::Temporal ? "temporal" : "none");
        for (const auto& [k, v] : command.as_object()) { r.renderer.set(k, v); set_source(r, k, QualitySource::CommandLine); }
        render_settings_from_json(command, r.settings, r.issues);
    }
    const Value* profile_key = r.keys.find("shaders.profile");
    const std::string shader_profile = profile_key != nullptr && profile_key->type() == core::json::Type::String ? (profile_key->as_string() == "default" ? std::string() : profile_key->as_string()) : shaders::default_profile();
    const auto rules = shaders::profile_rules(shader_profile);
    r.low_base = authored_low_forms || rules.low_variant;
    const bool refused_upscaler = r.low_base && !ships_upscaler && r.settings.upscaler != UpscalerBackend::None;
    if (refused_upscaler) apply_quality_value(r, *find_render_feature_key("render.upscaler"), Value("none"), QualitySource::Tier);
    if (q.capabilities != nullptr) {
        const rhi::Capabilities& caps = *q.capabilities;
        const auto gate = [&](std::string_view setting, std::uint32_t& value, std::uint32_t capped) {
            if (value == capped) return;
            value = capped;
            r.renderer.set(setting, Value(static_cast<std::int64_t>(value)));
            set_source(r, setting, QualitySource::Capability);
        };
        gate("msaa", r.settings.msaa, rhi::supported_samples(caps, r.settings.msaa));
        gate("shadow_atlas", r.settings.shadow_atlas, std::min(r.settings.shadow_atlas, caps.max_texture_size));
        gate("reflection_probe_atlas_max", r.settings.reflection_probe_atlas_max,
             r.settings.reflection_probe_atlas_max == 0 ? caps.max_texture_size : std::min(r.settings.reflection_probe_atlas_max, caps.max_texture_size));
        gate("reflection_probe_max_resolution", r.settings.reflection_probe_max_resolution, std::min(r.settings.reflection_probe_max_resolution, caps.max_texture_size));
        // a key that names a capability the device lacks takes its off state (manual 15, "Capability gates")
        for (const RenderFeatureKey& k : render_feature_keys()) {
            if (k.sw != SwitchKind::Settings || k.setting.empty() || k.capabilities.empty()) continue;
            std::string lacking;
            for (std::string_view rest = k.capabilities; !rest.empty();) {
                const std::size_t comma = rest.find(',');
                const std::string_view name = rest.substr(0, comma);
                bool known = false;
                if (!rhi::capability_present(caps, name, known) && known) lacking += (lacking.empty() ? "" : ", ") + std::string(name);
                rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            }
            if (lacking.empty()) continue;
            Value off;
            std::string error;
            const std::string_view cap_off = k.key == "gi.scene_clipmap" ? std::string_view("off") : k.off;
            if (!quality_value(k.key, cap_off, off, error)) continue;
            const Value now = render_settings_to_json(r.settings);
            if (const Value* v = now.find(k.setting); v != nullptr && value_text(*v) == value_text(off)) continue;
            apply_quality_value(r, k, off, QualitySource::Capability);
            r.lacking.emplace_back(std::string(k.key), std::move(lacking));
        }
        // the upscaler's chain: xess, fsr, none, each refusal named (manual 15, "Upscalers")
        if (r.settings.upscaler != UpscalerBackend::None) {
            std::string why;
            const UpscalerBackend runs = resolve_upscaler(caps, r.settings.upscaler, why);
            if (const RenderFeatureKey* k = find_render_feature_key("render.upscaler"); runs != r.settings.upscaler && k != nullptr) {
                apply_quality_value(r, *k, Value(upscaler_name(runs)), QualitySource::Capability);
                r.lacking.emplace_back(std::string(k->key), std::move(why));
            }
        }
    }
    constexpr std::uint8_t kMarched = 2;  // weather.clouds = volumetric
    if (const RenderFeatureKey* clouds = find_render_feature_key("weather.clouds"); q.software_clouds && clouds != nullptr) {
        const bool marched = r.settings.quality_clouds == kMarched;
        r.settings.clouds_as_layer = !marched || renderer_key_source(r, clouds->key) != QualitySource::CommandLine;
        if (marched && r.settings.clouds_as_layer) {
            apply_quality_value(r, *clouds, Value("layer"), QualitySource::Capability);
            r.lacking.emplace_back(std::string(clouds->key), "a graphics chip to march them on");
        }
    }
    if (r.settings.aa_method == AaMethod::Temporal) {
        QualitySource source = QualitySource::Default;
        if (r.low_base) {
            source = QualitySource::Tier;
            r.temporal_fallback_reason = "the low tier, low forms setting or low shader profile omits the temporal motion targets";
        } else if (q.capabilities != nullptr && !temporal_capable(*q.capabilities)) {
            source = QualitySource::Capability;
            r.temporal_fallback_reason = feature_refusal(*q.capabilities, "aa.method");
        } else if (!r.settings.scene_hdr) {
            source = QualitySource::Subsystem;
            r.temporal_fallback_reason = "the temporal method needs the HDR scene targets";
        }
        if (!r.temporal_fallback_reason.empty()) {
            const Value fallback(r.settings.post ? "fxaa" : "none");
            apply_quality_value(r, *find_render_feature_key("aa.method"), fallback, source);
        }
    }
    // the shader profile's rules, last: a penumbra its shaders do not compile is off (manual 15, "Shadow penumbra")
    if (!rules.shadow_penumbra && r.settings.shadow_penumbra != ShadowPenumbraTier::Off) {
        Value off;
        std::string error;
        if (const RenderFeatureKey* k = find_render_feature_key("shadows.penumbra"); k != nullptr && quality_value(k->key, k->off, off, error)) {
            apply_quality_value(r, *k, off, QualitySource::Process);
            r.uncompiled.emplace_back(std::string(k->key), shader_profile);
        }
    }
    const Value effective = render_settings_to_json(r.settings);
    for (const RenderFeatureKey& k : render_feature_keys()) {
        ResolvedFeature f;
        f.key = &k;
        if (k.sw == SwitchKind::Settings) {
            if (const Value* v = effective.find(k.setting)) f.state.state = value_text(*v);
            f.state.source = renderer_key_source(r, k.setting);
            f.state.reason = quality_source_reason(f.state.source, q);
        }
        if (k.sw == SwitchKind::None) { f.state.state = "-"; f.state.reason = "no run-time switch"; }
        if (k.state != nullptr) k.state(q, r, f.state);
        if (const Value* value = r.keys.find(k.key); value != nullptr && k.sw != SwitchKind::Settings) {
            f.state.state = value_text(*value);
            f.state.source = renderer_key_source(r, k.key);
            f.state.reason = quality_source_reason(f.state.source, q);
        }
        if (f.state.source == QualitySource::Capability) {
            f.state.reason += "; constrained by device limits";
            for (const auto& [key, caps_lacking] : r.lacking)
                if (key == k.key) f.state.reason += (key == "render.upscaler" ? ": " : ": the device lacks ") + caps_lacking;
        }
        if (k.key == "render.upscaler" && refused_upscaler) f.state.reason += "; the low forms ship no motion targets for an upscaler";
        if (k.key == "aa.method" && !r.temporal_fallback_reason.empty()) f.state.reason += "; " + r.temporal_fallback_reason;
        for (const auto& [key, profile] : r.uncompiled)
            if (key == k.key) f.state.reason += ": the shader profile " + profile + " compiles no variable penumbra";
        if (std::find(q.locked_keys.begin(), q.locked_keys.end(), k.key) != q.locked_keys.end()) f.state.reason += "; locked against player overrides";
        r.features.push_back(std::move(f));
    }
    return r;
}

namespace {
bool chosen_by_somebody(QualitySource s) noexcept {
    return s == QualitySource::Project || s == QualitySource::ProjectTier || s == QualitySource::Profile || s == QualitySource::ProfileTier || s == QualitySource::Game ||
           s == QualitySource::Player || s == QualitySource::CommandLine;
}
}  // namespace

std::string feature_list_path(const QualityResolution& r) {
    switch (renderer_key_source(r, "features")) {
        case QualitySource::ProjectTier: return "settings.quality.tiers." + r.tier + ".features";
        case QualitySource::Profile: return "the profile's settings.renderer.features";
        case QualitySource::ProfileTier: return "the profile's settings.quality.keys." + r.tier + ".features";
        case QualitySource::CommandLine: return "the command line's features";
        default: return std::string(kProjectFeatureList);
    }
}

std::vector<UnlistedFeature> settings_without_feature(const QualityResolution& r) {
    std::vector<UnlistedFeature> out;
    for (const ResolvedFeature& f : r.features) {
        const RenderFeatureKey& k = *f.key;
        // a feature's own setting has a value outside the feature only where a layer keyed it
        const bool on = k.sw == SwitchKind::Settings ? f.state.state != k.off : k.sw == SwitchKind::FeatureList && !k.feature_setting.empty() && r.keys.find(k.key) != nullptr;
        if (!on) continue;
        for (std::string_view rest = k.depends; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const RenderFeatureKey* needs = find_render_feature_key(rest.substr(0, comma));
            rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            // a feature a layer switched off by its key is no surprise
            if (needs == nullptr || needs->sw != SwitchKind::FeatureList || r.keys.find(needs->key) != nullptr || listed_feature(r.renderer, needs->feature_type) != nullptr) continue;
            out.push_back({&k, f.state.state, needs->feature_type, chosen_by_somebody(f.state.source), feature_list_path(r)});
        }
    }
    return out;
}
std::string_view unlisted_setting_name(const UnlistedFeature& u) noexcept { return u.setting->setting.empty() ? u.setting->key : u.setting->setting; }
std::string unlisted_feature_text(const UnlistedFeature& u) {
    return std::string(unlisted_setting_name(u)) + " is on and does nothing: " + u.list + " lists no " + std::string(u.type);
}

std::string_view render_feature_key_gap_kind(const RenderFeatureKey& k) noexcept {
    if (k.sw == SwitchKind::None) return "no switch";
    if (k.status == OffStatus::Broken) return "broken off-state";
    if (k.status == OffStatus::Undefined) return "undefined off-state";
    return k.wrong_rule.empty() ? std::string_view{} : std::string_view("wrong rule");
}

std::string_view render_feature_key_gap_reason(const RenderFeatureKey& k) noexcept {
    return k.wrong_rule.empty() || k.status == OffStatus::Broken || k.status == OffStatus::Undefined || k.sw == SwitchKind::None ? k.off_image : k.wrong_rule;
}

std::string_view switch_kind_name(SwitchKind k) noexcept {
    switch (k) {
        case SwitchKind::Settings: return "settings";
        case SwitchKind::FeatureList: return "feature list";
        case SwitchKind::Component: return "component";
        case SwitchKind::Budget: return "budget";
        case SwitchKind::Process: return "process";
        case SwitchKind::Host: return "host";
        case SwitchKind::None: break;
    }
    return "none";
}

std::string_view apply_class_name(ApplyClass a) noexcept {
    switch (a) {
        case ApplyClass::Frame: return "frame";
        case ApplyClass::Variant: return "variant";
        case ApplyClass::Resource: return "resource";
        case ApplyClass::Bake: return "bake";
        case ApplyClass::Start: return "start";
        case ApplyClass::Restart: return "restart";
        case ApplyClass::None: break;
    }
    return "none";
}

std::string_view cost_class_name(CostClass c) noexcept {
    switch (c) {
        case CostClass::PerPixel: return "per pixel";
        case CostClass::PerLight: return "per light";
        case CostClass::PerInstance: return "per instance";
        case CostClass::Fixed: return "fixed";
        case CostClass::Memory: return "memory";
        case CostClass::Cpu: return "cpu";
        case CostClass::None: break;
    }
    return "none";
}

std::string_view off_status_name(OffStatus s) noexcept {
    switch (s) {
        case OffStatus::Coherent: return "coherent";
        case OffStatus::Broken: return "broken";
        case OffStatus::Undefined: return "undefined";
        case OffStatus::Same: return "same image";
        case OffStatus::NotApplicable: break;
    }
    return "parameter";
}

std::string_view quality_source_name(QualitySource s) noexcept {
    switch (s) {
        case QualitySource::Default: return "default";
        case QualitySource::Family: return "family";
        case QualitySource::Project: return "project";
        case QualitySource::EngineProfile: return "engine profile";
        case QualitySource::Profile: return "profile";
        case QualitySource::CommandLine: return "command line";
        case QualitySource::Game: return "game";
        case QualitySource::Player: return "player";
        case QualitySource::Capability: return "capability";
        case QualitySource::Platform: return "platform";
        case QualitySource::Host: return "host";
        case QualitySource::Component: return "component";
        case QualitySource::Process: return "process";
        case QualitySource::Subsystem: return "subsystem";
        case QualitySource::Tier: return "tier";
        case QualitySource::ProjectTier: return "project tier";
        case QualitySource::ProfileTier: return "profile tier";
    }
    return "default";
}


}  // namespace jage::renderer
