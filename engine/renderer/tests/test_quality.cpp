#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/quality_matrix.hpp"

namespace rn = jage::renderer;
namespace json = jage::core::json;

namespace {
json::Value parsed(const char* text) {
    json::Value v;
    json::ParseError e;
    JAGE_CHECK(json::parse(text, v, e));
    return v;
}
std::string today(const json::Value& project, const json::Value* profile, std::string_view name, std::string_view family) {
    rn::RenderSettings s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::project_renderer_json(project, profile, name, family), s, issues);
    return json::write(rn::render_settings_to_json(s)) + json::write(rn::project_renderer_json(project, profile, name, family));
}
const rn::ResolvedFeature* feature(const rn::QualityResolution& r, std::string_view key) {
    for (const rn::ResolvedFeature& f : r.features) if (f.key->key == key) return &f;
    return nullptr;
}
}  // namespace

// Acceptance (a) and (b): today's settings for every project and profile, every renderer key registered.
JAGE_TEST(quality, the_resolver_reproduces_todays_settings_for_every_project_and_profile) {
    std::vector<jage::scene::Project> projects(3);
    const char* folders[] = {JAGE_SOURCE_ROOT "/tests/testgame/project", JAGE_SOURCE_ROOT "/templates/game", JAGE_SOURCE_ROOT "/engine/player/tests/fixtures/colliders"};
    std::vector<std::pair<json::Value, std::vector<jage::scene::Profile>>> cases;
    for (std::size_t i = 0; i < 3; ++i) {
        std::string error;
        JAGE_CHECK(projects[i].open(folders[i], error));
        cases.emplace_back(projects[i].settings(), projects[i].profiles());
    }
    // every key in the base and other values in the profile, plus an invalid value over a valid one
    rn::RenderSettings odd;
    odd.msaa = 2; odd.shadow_atlas = 1024; odd.shadow_filter = 2; odd.post = false; odd.max_lights_per_cluster = 12; odd.water_weather_tier = rn::WaterWeatherTier::Medium;
    odd.additional_lights = rn::AdditionalLights::PerVertex; odd.sh_evaluation = rn::ShEvaluation::Mixed; odd.impostor_frame_size = 256; odd.hlod = false;
    json::Value all(json::Object{});
    all.set("renderer", rn::render_settings_to_json(odd));
    cases.emplace_back(all, std::vector<jage::scene::Profile>{
        {"low", parsed(R"({ "renderer": { "msaa": 8, "shadow_filter": 0, "impostor_frame_size": 100, "sh_evaluation": "sometimes" } })")},
        {"deck", parsed(R"({ "renderer": { "shadow_atlas": 8192, "water_weather_tier": "high" } })")}});
    cases.emplace_back(parsed(R"({ "renderer": { "shadow_filter": 3 } })"), std::vector<jage::scene::Profile>{{"desktop", parsed(R"({ "renderer": { "max_lights_per_cluster": 16 } })")}});
    std::size_t compared = 0;
    for (const auto& [settings, profiles] : cases) {
        std::vector<std::string_view> names = {"", "desktop", "low", "deck", "mobile"};
        for (const jage::scene::Profile& p : profiles) names.push_back(p.name);
        for (const std::string_view name : names)
            for (const std::string_view family : {std::string_view{}, std::string_view{"desktop"}, std::string_view{"mobile"}}) {
                const json::Value* profile = nullptr;
                for (const jage::scene::Profile& p : profiles) if (p.name == name) profile = &p.settings;
                rn::QualityRequest q;
                q.project_settings = &settings;
                q.profile_settings = profile;
                q.profile = name;
                q.family = family;
                const rn::QualityResolution r = rn::resolve_quality(q);
                if (r.temporal_fallback_reason.empty())
                    JAGE_CHECK(json::write(rn::render_settings_to_json(r.settings)) + json::write(r.renderer) == today(settings, profile, name, family));
                else JAGE_CHECK(r.settings.aa_method == (r.settings.post ? rn::AaMethod::Fxaa : rn::AaMethod::None));
                ++compared;
            }
    }
    JAGE_CHECK(compared >= 90);
    // (b): every key of the settings object maps to one registered key, and every settings key's binding exists
    const json::Value keys = rn::render_settings_to_json(rn::RenderSettings{});
    for (const auto& [k, v] : keys.as_object()) JAGE_CHECK(k == "features" || rn::render_feature_key_of_setting(k) != nullptr);
    // aa.fxaa's setting is read only, as the alias of aa_method, which the object writes
    for (const rn::RenderFeatureKey& k : rn::render_feature_keys()) JAGE_CHECK(k.sw != rn::SwitchKind::Settings || keys.find(k.setting) != nullptr || (k.key == "aa.fxaa" && keys.find("aa_method") != nullptr));
    // fxaa is read as the alias of aa_method where the object sets none; the key offers none and fxaa, and the object writes aa_method alone
    const auto method_of = [](const char* text, std::size_t& issues) {
        rn::RenderSettings s;
        std::vector<std::string> out;
        rn::render_settings_from_json(parsed(text), s, out);
        issues = out.size();
        return s.aa_method;
    };
    std::size_t issues = 0;
    JAGE_CHECK(method_of(R"({ "fxaa": true })", issues) == rn::AaMethod::Fxaa && issues == 0);
    JAGE_CHECK(method_of(R"({ "aa_method": "none", "fxaa": true })", issues) == rn::AaMethod::None && issues == 0);
    JAGE_CHECK(method_of(R"({ "aa_method": "fxaa" })", issues) == rn::AaMethod::Fxaa && issues == 0);
    JAGE_CHECK(method_of(R"({ "aa_method": "temporal" })", issues) == rn::AaMethod::Temporal && issues == 0);
    JAGE_CHECK(keys.find("fxaa") == nullptr && keys.find("aa_method")->as_string() == "none");
    JAGE_CHECK(rn::find_render_feature_key("aa.method") != nullptr && rn::find_render_feature_key("aa.method")->states == "none|fxaa|temporal");
}

JAGE_TEST(quality, lod_arrival_fade_is_one_project_value) {
    rn::RenderSettings settings;
    std::vector<std::string> issues;
    JAGE_CHECK(!settings.lod_arrival_fade);
    rn::render_settings_from_json(parsed(R"({"lod_arrival_fade":true})"), settings, issues);
    JAGE_CHECK(settings.lod_arrival_fade && issues.empty());
    rn::RenderSettings copy;
    rn::render_settings_from_json(rn::render_settings_to_json(settings), copy, issues);
    JAGE_CHECK(copy.lod_arrival_fade && issues.empty());
}

JAGE_TEST(quality, every_rendering_setting_has_a_group_label_and_visible_effect) {
    constexpr std::string_view groups[] = {"Light", "Shadows", "Reflections", "Edges", "Sharpness and scale", "Post", "Limits"};
    for (const rn::RenderFeatureKey& k : rn::render_feature_keys()) {
        if (k.sw != rn::SwitchKind::Settings && k.feature_setting.empty()) continue;
        const bool ok = std::ranges::any_of(groups, [&](std::string_view group) { return k.group == group; }) &&
                        !k.label.empty() && k.label != k.key && k.description.size() > 12 && k.description.ends_with('.') && !k.states.empty();
        if (!ok) std::printf("    incomplete Rendering row for %s\n", std::string(k.key).c_str());
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(quality, refreshed_project_settings_keep_game_choices_and_follow_the_new_tier) {
    rn::QualitySettings live;
    live.configure({}, {}, {});
    JAGE_CHECK(live.set("aa.sharpness", "0.4"));
    live.refresh_project(parsed(R"({"renderer":{"aa_sharpness":0.1,"contact_shadow_length":0.75},"quality":{"default":"medium"}})"));
    JAGE_CHECK(live.requested().settings.aa_sharpness == 0.4f && live.requested().tier == "medium");
    JAGE_CHECK(live.requested().settings.contact_shadow_length == 0.75f && live.live_change_pending());
    JAGE_CHECK(live.unset("aa.sharpness") && live.requested().settings.aa_sharpness == 0.1f);
}

JAGE_TEST(quality, a_tier_replaces_the_whole_list_of_sun_level_ends_and_can_restore_auto) {
    auto project = parsed(R"({"renderer":{"shadow_distance":250,"shadow_level_ends":{"metres":[8,25.25,60]}},
        "quality":{"tiers":{"medium":{"shadows.level_ends":{"shares":[0.05,0.2]}},"low":{"shadow_level_ends":"auto"}}}})");
    JAGE_CHECK(rn::quality_issues(project, nullptr).empty());
    rn::QualityRequest q;
    q.project_settings = &project;
    q.tier = "high";
    const auto high = rn::resolve_quality(q);
    const auto* key = feature(high, "shadows.level_ends");
    JAGE_CHECK(high.issues.empty() && key && key->state.source == rn::QualitySource::Project && key->key->apply == rn::ApplyClass::Frame);
    JAGE_CHECK(high.settings.shadow_level_ends.inner[2] == 60 && !high.settings.shadow_level_ends.shares);
    q.tier = "medium";
    const auto medium = rn::resolve_quality(q);
    JAGE_CHECK(medium.issues.empty() && rn::renderer_key_source(medium, "shadow_level_ends") == rn::QualitySource::ProjectTier);
    const auto& ends = medium.settings.shadow_level_ends;
    JAGE_CHECK(ends.shares && ends.inner[0] == 0.05 && ends.inner[1] == 0.2 && ends.inner[2] == 0);
    const auto report = rn::quality_report_json(medium, q);
    bool reported = false;
    for (const auto& entry : report.find("keys")->as_array()) if (entry.find("key")->as_string() == "shadows.level_ends") {
        rn::ShadowLevelEnds read;
        reported = rn::parse_shadow_level_ends(parsed(entry.find("state")->as_string().c_str()), read) && read == ends;
    }
    JAGE_CHECK(reported);
    q.tier = "low";
    const auto low = rn::resolve_quality(q);
    JAGE_CHECK(low.issues.empty() && low.settings.shadow_level_ends == rn::ShadowLevelEnds{});
    project.set("quality", parsed(R"({"current":0,"platform_default":{"Standalone":1},"levels":[
        {"shadow_level_ends":{"metres":[5]}},{"shadow_level_ends":{"shares":[0.125]}}]})"));
    const auto level = rn::resolve_quality(q);
    JAGE_CHECK(level.issues.empty() && level.settings.shadow_level_ends.shares && level.settings.shadow_level_ends.inner[0] == 0.125);
    const auto profile = parsed(R"({"quality":{"keys":{"low":{"shadows.level_ends":{"metres":[12,30]}}}}})");
    q.profile_settings = &profile;
    JAGE_CHECK(rn::quality_issues(project, &profile).empty() && rn::resolve_quality(q).settings.shadow_level_ends.inner[1] == 30);
    const auto command = parsed(R"({"shadows.level_ends":"auto"})");
    q.command_keys = &command;
    JAGE_CHECK(rn::resolve_quality(q).settings.shadow_level_ends == rn::ShadowLevelEnds{});
}

JAGE_TEST(quality, invalid_sun_level_ends_leave_the_previous_setting_whole) {
    rn::RenderSettings s;
    s.shadow_level_ends = {{8, 24, 64}, false};
    const auto before = s.shadow_level_ends;
    for (const char* text : {"null", "[]", R"("manual")", "{}", R"({"metres":[]})", R"({"metres":[0]})", R"({"metres":[1,1]})",
                             R"({"shares":[0.5,0.2]})", R"({"shares":[1]})", R"({"metres":[1,2,3,4]})", R"({"metres":[-1]})",
                             R"({"shares":["0.2"]})", R"({"metres":[1e60]})", R"({"metres":[1],"shares":[0.4]})", R"({"other":[1]})"}) {
        const auto value = parsed(text);
        std::string why;
        JAGE_CHECK(!rn::validate_quality_value("shadows.level_ends", value, why) && why.find("shadows.level_ends") != std::string::npos);
        std::vector<std::string> issues;
        rn::render_settings_from_json(json::Value(json::Object{{"shadow_level_ends", value}}), s, issues);
        JAGE_CHECK(issues.size() == 1 && issues.front().find("shadow_level_ends") != std::string::npos && s.shadow_level_ends == before);
    }
    const auto bad = parsed(R"({"quality":{"tiers":{"medium":{"shadows.level_ends":{"shares":[2]}}},"levels":[{"shadow_level_ends":{}}]}})");
    JAGE_CHECK(rn::quality_issues(bad, nullptr).size() == 2);
}

JAGE_TEST(quality, occlusion_thickness_is_positive_on_every_tier) {
    const auto command = parsed(R"({"ao.thickness":0.125})");
    const auto project_keys = parsed(R"({"quality":{"tiers":{"high":{"ao.thickness":0}}},"renderer":{"ao_thickness":0.25}})");
    rn::QualityRequest high;
    high.tier = "high";
    high.project_settings = &project_keys;
    const auto invalid = rn::resolve_quality(high);
    JAGE_CHECK(invalid.settings.ao_thickness == rn::kAoThickness && invalid.issues.size() == 1);
    for (const auto tier : rn::kQualityTiers) {
        rn::QualityRequest q;
        q.tier = tier;
        const auto base = rn::resolve_quality(q);
        JAGE_CHECK(base.settings.ao_thickness == 0.15f);
        q.command_keys = &command;
        const auto own = rn::resolve_quality(q);
        JAGE_CHECK(own.issues.empty() && own.settings.ao_thickness == 0.125f && own.settings.ambient_occlusion == base.settings.ambient_occlusion);
        rn::RenderSettings again;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::render_settings_to_json(own.settings), again, issues);
        JAGE_CHECK(issues.empty() && again.ao_thickness == 0.125f);
    }
    for (const double bad : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), 1e300}) {
        rn::RenderSettings settings;
        settings.ao_thickness = 0.5f;
        const json::Value value(bad);
        std::vector<std::string> issues;
        rn::render_settings_from_json(json::Value(json::Object{{"ao_thickness", value}}), settings, issues);
        JAGE_CHECK(settings.ao_thickness == rn::kAoThickness && issues.size() == 1 && issues.front().contains("ao_thickness"));
        std::string why;
        const json::Value project(json::Object{{"renderer", json::Value(json::Object{{"ao_thickness", value}})}});
        rn::QualityRequest q;
        q.project_settings = &project;
        const auto result = rn::resolve_quality(q);
        JAGE_CHECK(result.issues.size() == 1 && result.issues.front().contains("ao_thickness") && result.settings.ao_thickness == rn::kAoThickness);
        JAGE_CHECK(!rn::validate_quality_value("ao.thickness", value, why));
    }
}

JAGE_TEST(quality, a_shadow_views_mesh_level_may_err_by_one_texel_on_every_tier) {
    const auto command = parsed(R"({"shadows.lod_threshold":0.5,"shadows.lod_groups":true})");
    for (const auto tier : rn::kQualityTiers) {
        rn::QualityRequest q;
        q.tier = tier;
        const auto base = rn::resolve_quality(q);
        JAGE_CHECK(base.settings.shadow_lod_threshold == 1 && !base.settings.shadow_lod_groups);
        q.command_keys = &command;
        const auto own = rn::resolve_quality(q);
        JAGE_CHECK(own.issues.empty() && own.settings.shadow_lod_threshold == 0.5f && own.settings.shadow_lod_groups);
        const auto saved = rn::render_settings_to_json(own.settings);
        rn::RenderSettings again;
        std::vector<std::string> issues;
        rn::render_settings_from_json(saved, again, issues);
        JAGE_CHECK(again.shadow_lod_threshold == 0.5f && again.shadow_lod_groups);
    }
}

// aa.fxaa is aa.method's alias in every layer: aa.method in the same layer wins, a lock on aa.method holds the alias too, the source of
// both keys is the layer that set the method, and a legacy "fxaa" over a lower layer's "aa_method" is that layer's method.
JAGE_TEST(quality, the_fxaa_alias_follows_aa_method_in_precedence_locks_and_sources) {
    const auto state_of = [](const rn::QualityResolution& r, std::string_view key) {
        for (const rn::ResolvedFeature& f : r.features) if (f.key != nullptr && f.key->key == key) return f.state;
        return rn::QualityState{};
    };
    const json::Value empty = parsed(R"({})");
    // the same layer: aa.method wins over the alias
    const json::Value game = parsed(R"({ "aa.method": "none", "aa.fxaa": true })");
    rn::QualityRequest q;
    q.project_settings = &empty;
    q.game_keys = &game;
    rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.settings.aa_method == rn::AaMethod::None);
    // a lock on aa.method keeps the player's alias out
    const json::Value player = parsed(R"({ "aa.fxaa": true })");
    const std::string locked[] = {"aa.method"};
    rn::QualityRequest ql;
    ql.project_settings = &empty;
    ql.player_keys = &player;
    ql.locked_keys = locked;
    const rn::QualityResolution rl = rn::resolve_quality(ql);
    JAGE_CHECK(rl.settings.aa_method == rn::AaMethod::None);
    // the project's legacy "fxaa": both keys name the project
    const json::Value project_fxaa = parsed(R"({ "renderer": { "fxaa": true } })");
    rn::QualityRequest qp;
    qp.project_settings = &project_fxaa;
    const rn::QualityResolution rp = rn::resolve_quality(qp);
    JAGE_CHECK(rp.settings.aa_method == rn::AaMethod::Fxaa);
    JAGE_CHECK(state_of(rp, "aa.method").source == rn::QualitySource::Project && state_of(rp, "aa.fxaa").source == rn::QualitySource::Project);
    // the project's "fxaa": false and --set aa.method=fxaa: both keys name the command line
    const json::Value project_off = parsed(R"({ "renderer": { "fxaa": false } })");
    const json::Value command = parsed(R"({ "aa.method": "fxaa" })");
    rn::QualityRequest qc;
    qc.project_settings = &project_off;
    qc.command_keys = &command;
    const rn::QualityResolution rc = rn::resolve_quality(qc);
    JAGE_CHECK(rc.settings.aa_method == rn::AaMethod::Fxaa && state_of(rc, "aa.fxaa").state == "true");
    JAGE_CHECK(state_of(rc, "aa.method").source == rn::QualitySource::CommandLine && state_of(rc, "aa.fxaa").source == rn::QualitySource::CommandLine);
    // a lower layer's "aa_method": "none" under a higher layer's legacy "fxaa": true
    const json::Value project_none = parsed(R"({ "renderer": { "aa_method": "none" } })");
    const json::Value profile_fxaa = parsed(R"({ "renderer": { "fxaa": true } })");
    rn::QualityRequest qh;
    qh.project_settings = &project_none;
    qh.profile_settings = &profile_fxaa;
    qh.profile = "desktop";
    const rn::QualityResolution rh = rn::resolve_quality(qh);
    std::printf("    same layer %d, locked %d, project fxaa %d (sources %d, %d), command over project %d, profile fxaa over project none %d\n", static_cast<int>(r.settings.aa_method),
                static_cast<int>(rl.settings.aa_method), static_cast<int>(rp.settings.aa_method), static_cast<int>(state_of(rp, "aa.method").source), static_cast<int>(state_of(rp, "aa.fxaa").source),
                static_cast<int>(rc.settings.aa_method), static_cast<int>(rh.settings.aa_method));
    JAGE_CHECK(rh.settings.aa_method == rn::AaMethod::Fxaa && state_of(rh, "aa.method").source == rn::QualitySource::Profile);
}

JAGE_TEST(quality, temporal_quality_and_sharpness_resolve_from_project_and_command_keys) {
    const json::Value project = parsed(R"({"renderer":{"aa_method":"temporal","aa_temporal_quality":"low","aa_sharpness":0.25}})");
    const json::Value command = parsed(R"({"aa.sharpness":0.6})");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.command_keys = &command;
    q.tier = "high";
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty());
    JAGE_CHECK(r.settings.aa_method == rn::AaMethod::Temporal);
    JAGE_CHECK(r.settings.aa_temporal_quality == rn::AaTemporalQuality::Low);
    JAGE_CHECK(std::fabs(r.settings.aa_sharpness - 0.6f) < 1e-6f);
    JAGE_CHECK(feature(r, "aa.method") != nullptr && feature(r, "aa.method")->state.state == "temporal");
    JAGE_CHECK(feature(r, "aa.temporal_quality") != nullptr && feature(r, "aa.temporal_quality")->state.state == "low");
    JAGE_CHECK(feature(r, "aa.sharpness") != nullptr && feature(r, "aa.sharpness")->state.source == rn::QualitySource::CommandLine);
    JAGE_CHECK(rn::find_render_feature_key("aa.method")->apply == rn::ApplyClass::Variant && rn::find_render_feature_key("aa.method")->depends.empty());
    JAGE_CHECK(rn::find_render_feature_key("aa.temporal_quality")->apply == rn::ApplyClass::Resource);
    const json::Value medium = rn::quality_preset("medium");
    JAGE_CHECK(medium.find("aa_temporal_quality") != nullptr && medium.find("aa_temporal_quality")->as_string() == "high");
}

JAGE_TEST(quality, a_low_base_runs_a_temporal_upscaler_only_if_the_tier_ships_motion) {
    const json::Value project = parsed(R"({"quality":{"tiers":{"battery":{"base":"low"},"phone":{"base":"medium","low_forms":true},"full":{"base":"low","low_forms":false},"fast":{"base":"low","upscaler":"fsr"}}}})");
    const json::Value choice = parsed(R"({"render.upscaler":"fsr"})");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.tier = "battery";
    q.game_keys = &choice;
    auto check_low = [&] {
        const auto r = rn::resolve_quality(q);
        const auto* key = feature(r, "render.upscaler");
        JAGE_CHECK(r.low_base && r.settings.upscaler == rn::UpscalerBackend::None);
        JAGE_CHECK(key != nullptr && key->state.source == rn::QualitySource::Tier && key->state.reason.find("motion") != std::string::npos);
    };
    check_low();
    q.tier = "phone";
    check_low();
    const json::Value unlock = parsed(R"({"quality.low_forms":false,"render.upscaler":"fsr"})");
    q.game_keys = &unlock;
    check_low();
    q.tier = "full";
    JAGE_CHECK(rn::resolve_quality(q).settings.upscaler == rn::UpscalerBackend::Fsr);
    q.game_keys = nullptr;
    q.player_keys = &choice;
    q.tier = "low";
    check_low();
    q.player_keys = nullptr;
    q.command_keys = &choice;
    check_low();
    q.tier = "fast";
    JAGE_CHECK(rn::resolve_quality(q).settings.upscaler == rn::UpscalerBackend::Fsr);
    q.tier = "high";
    JAGE_CHECK(rn::resolve_quality(q).settings.upscaler == rn::UpscalerBackend::Fsr);
    const auto previous = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    check_low();
    jage::shaders::set_default_profile(previous);
    const auto startup = parsed(R"({"shaders.profile":"low","render.upscaler":"fsr"})");
    q.command_keys = &startup;
    check_low();
}

JAGE_TEST(quality, temporal_aa_follows_the_authored_forms_and_the_shader_profile) {
    const auto project = parsed(R"({"quality":{"tiers":{"phone":{"base":"medium","low_forms":true}}}})");
    const auto temporal = parsed(R"({"aa.method":"temporal"})");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.tier = "phone";
    q.game_keys = &temporal;
    const auto phone = rn::resolve_quality(q);
    JAGE_CHECK(phone.settings.aa_method != rn::AaMethod::Temporal && !phone.temporal_fallback_reason.empty());
    const auto profile = parsed(R"({"quality":{"keys":{"phone":{"low_forms":false}}}})");
    q.profile_settings = &profile;
    JAGE_CHECK(rn::resolve_quality(q).settings.aa_method == rn::AaMethod::Temporal);
    const auto previous = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    const auto low = rn::resolve_quality(q);
    jage::shaders::set_default_profile(previous);
    JAGE_CHECK(low.settings.aa_method != rn::AaMethod::Temporal && !low.temporal_fallback_reason.empty());
}

JAGE_TEST(quality, temporal_request_falls_back_when_the_tier_device_or_scene_cannot_hold_it) {
    const json::Value temporal = parsed(R"({"aa.method":"temporal"})");
    const jage::rhi::Capabilities heap = jage::rhi::full_class_capabilities(jage::rhi::DeviceClass::Heap, nullptr);
    const jage::rhi::Capabilities gl = jage::rhi::full_class_capabilities(jage::rhi::DeviceClass::Gl31, nullptr);
    rn::QualityRequest q;
    q.tier = "low"; q.command_keys = &temporal; q.capabilities = &heap;
    const rn::QualityResolution low = rn::resolve_quality(q);
    JAGE_CHECK(low.settings.aa_method == rn::AaMethod::Fxaa && feature(low, "aa.method")->state.source == rn::QualitySource::Tier);
    JAGE_CHECK(feature(low, "aa.method")->state.reason.find("low tier") != std::string::npos);
    const json::Value custom = parsed(R"({"quality":{"tiers":{"battery":{"base":"low"}}}})");
    q.project_settings = &custom; q.tier = "battery";
    const rn::QualityResolution low_child = rn::resolve_quality(q);
    JAGE_CHECK(low_child.low_base && low_child.settings.aa_method == rn::AaMethod::Fxaa);
    q.project_settings = nullptr;
    q.tier = "high"; q.capabilities = &gl;
    const rn::QualityResolution slot = rn::resolve_quality(q);
    JAGE_CHECK(slot.settings.aa_method == rn::AaMethod::Fxaa && feature(slot, "aa.method")->state.source == rn::QualitySource::Capability);
    JAGE_CHECK(feature(slot, "aa.method")->state.reason.find("reactive channel") != std::string::npos);
    q.capabilities = &heap;
    const json::Value ldr = parsed(R"({"renderer":{"scene_hdr":false}})");
    q.project_settings = &ldr;
    const rn::QualityResolution no_hdr = rn::resolve_quality(q);
    JAGE_CHECK(no_hdr.settings.aa_method == rn::AaMethod::Fxaa);
    JAGE_CHECK(feature(no_hdr, "aa.method")->state.reason.find("HDR scene targets") != std::string::npos);
    const json::Value no_post = parsed(R"({"renderer":{"post":false}})");
    q.project_settings = &no_post;
    const rn::QualityResolution raw = rn::resolve_quality(q);
    JAGE_CHECK(raw.settings.aa_method == rn::AaMethod::Temporal);
    q.tier = "low";
    const rn::QualityResolution no_post_low = rn::resolve_quality(q);
    JAGE_CHECK(no_post_low.settings.aa_method == rn::AaMethod::None);
}

JAGE_TEST(quality, a_project_selects_temporal_on_desktop_and_keeps_mobile_samples) {
    const json::Value project = parsed(R"({ "renderer": { "msaa": 4 } })");
    const json::Value desktop = parsed(R"({ "renderer": { "aa_method": "temporal", "aa_temporal_quality": "high", "aa_sharpness": 0.3 } })");
    const json::Value mobile = parsed("{}");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.profile_settings = &desktop; q.profile = "desktop";
    const rn::QualityResolution pc = rn::resolve_quality(q);
    q.profile_settings = &mobile; q.profile = "mobile"; q.family = "mobile";
    const rn::QualityResolution phone = rn::resolve_quality(q);
    JAGE_CHECK(pc.settings.aa_method == rn::AaMethod::Temporal && pc.settings.aa_temporal_quality == rn::AaTemporalQuality::High);
    JAGE_CHECK(std::fabs(pc.settings.aa_sharpness - 0.3f) < 1e-6f);
    JAGE_CHECK(phone.settings.aa_method != rn::AaMethod::Temporal && phone.settings.msaa == 4);
}

JAGE_TEST(quality, layers_name_their_source_and_the_report_lists_the_gaps) {
    const json::Value project = parsed(R"({ "renderer": { "shadow_filter": 3, "bogus": 1, "features": [ { "type": "ScreenSpaceAmbientOcclusion" } ] } })");
    const json::Value profile = parsed(R"({ "renderer": { "max_lights_per_cluster": 16 } })");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.profile_settings = &profile;
    q.profile = "low";
    q.family = "mobile";
    q.tier = "medium";
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.tier == "medium" && r.tier_source == rn::QualitySource::CommandLine);
    JAGE_CHECK(feature(r, "shadows.filter")->state.state == "3" && feature(r, "shadows.filter")->state.source == rn::QualitySource::Project);
    JAGE_CHECK(feature(r, "shadows.atlas")->state.state == "2048" && feature(r, "shadows.atlas")->state.source == rn::QualitySource::Tier);
    JAGE_CHECK(feature(r, "lights.cluster_cap")->state.state == "16" && feature(r, "lights.cluster_cap")->state.source == rn::QualitySource::Profile);
    JAGE_CHECK(feature(r, "gi.ambient_eval")->state.source == rn::QualitySource::Default && feature(r, "aa.msaa")->state.source == rn::QualitySource::Default);
    JAGE_CHECK(feature(r, "water.tier")->state.state == "medium" && feature(r, "water.tier")->state.source == rn::QualitySource::Tier);
    JAGE_CHECK(feature(r, "ao.ssao")->state.state == "present" && feature(r, "ao.ssao")->state.source == rn::QualitySource::Project);
    JAGE_CHECK(r.issues.size() == 1 && r.issues[0] == "renderer: unknown key bogus");
    rn::QualityRequest phone;
    phone.family = "mobile";
    phone.platform = "android";
    const rn::QualityResolution p = rn::resolve_quality(phone);
    JAGE_CHECK(p.tier == "low" && p.tier_source == rn::QualitySource::Family);
    JAGE_CHECK(feature(p, "water.tier")->state.state == "low" && feature(p, "water.tier")->state.source == rn::QualitySource::Tier);
    phone.family = "";
    const rn::QualityResolution a = rn::resolve_quality(phone);
    // the tier decides on Android too: high leaves the water and weather tier at auto
    JAGE_CHECK(a.tier == "high" && feature(a, "water.tier")->state.state == "auto");
    phone.tier = "ultra";
    JAGE_CHECK(rn::resolve_quality(phone).issues.size() == 1);
    // (c): the report's gap list names the keys without a switch or with a broken off-state
    const json::Value report = rn::quality_report_json(r, q);
    std::vector<std::string> gaps;
    for (const json::Value& g : report.find("gaps")->as_array()) gaps.push_back(g.find("key")->as_string());
    for (const char* k : {"lights.clusters", "lights.record_caps"})
        JAGE_CHECK(std::find(gaps.begin(), gaps.end(), k) != gaps.end());
    JAGE_CHECK(gaps.size() == 2);
    // the fold closes the cap's gap and post.effects the post gap; the tier floors close the shadow and reflection gaps; the master switches are debug keys
    for (const char* k : {"aa.fxaa", "decals.technique", "quality.low_forms", "lights.cluster_cap", "post.effects", "post.enabled", "lights.fold", "shadows.enabled", "shadows.sun",
                          "shadows.local_resolution", "shadows.local_atlas", "shadows.local_update", "shadows.local_moving_interval", "shadows.sun_update", "shadows.atlas", "reflections.max_probes", "lights.additional", "weather.rain_density", "vegetation.density", "textures.mip_limit", "render.scale", "render.scale_filter", "render.mip_bias"})
        JAGE_CHECK(std::find(gaps.begin(), gaps.end(), k) == gaps.end());
    JAGE_CHECK(report.find("keys")->as_array().size() == r.features.size() && report.find("quality_tier")->as_string() == "medium");
}

// The command and its MCP twin's arguments: every subsystem's keys reach the jage binary; a tier jage play refuses is refused.
JAGE_TEST(quality, the_report_command_resolves_a_project_with_every_subsystems_keys) {
    const std::string_view args[] = {"quality", "report", JAGE_SOURCE_ROOT "/tests/testgame/project", "--profile", "low", "--platform-family", "mobile", "--json"};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    json::Value report;
    json::ParseError perr;
    JAGE_CHECK(json::parse(res.stdout_text, report, perr));
    std::vector<std::string> gaps, keys;
    for (const json::Value& g : report.find("gaps")->as_array()) gaps.push_back(g.find("key")->as_string());
    for (const json::Value& k : report.find("keys")->as_array()) keys.push_back(k.find("key")->as_string() + "=" + k.find("state")->as_string());
    JAGE_CHECK(std::find(gaps.begin(), gaps.end(), "lights.record_caps") != gaps.end());
    for (const char* k : {"vfx.budget", "decals.technique"}) JAGE_CHECK(std::find(gaps.begin(), gaps.end(), k) == gaps.end());
    for (const char* k : {"vfx.budget=mobile", "lights.cluster_cap=8", "water.tier=low", "weather.clouds=auto", "water.ocean_tier=auto", "quality.low_forms=true",
                          "weather.rain_density=0.5", "vegetation.density=0.5", "textures.mip_limit=1"})
        JAGE_CHECK(std::find(keys.begin(), keys.end(), k) != keys.end());
    JAGE_CHECK(report.find("quality_tier")->as_string() == "low" && report.find("quality_tier_source")->as_string() == "family");
    const json::Value& issues = *report.find("issues");
    JAGE_CHECK(issues.as_array().size() == 1 && issues.as_array()[0].as_string().find("no profile low") != std::string::npos);
    const std::string_view auto_tier[] = {"quality", "report", "--tier", "auto"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, auto_tier, res, 2));
}

JAGE_TEST(quality, low_forms_take_the_low_terrain_lod_without_overriding_an_explicit_distance) {
    std::vector<std::string> issues;
    rn::RenderSettings forms, override, high, switched;
    rn::render_settings_from_json(parsed(R"({"low_forms":true})"), forms, issues);
    rn::render_settings_from_json(parsed(R"({"low_forms":true,"terrain_lod_distance":72})"), override, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), high, issues);
    rn::render_settings_from_json(parsed(R"({"low_forms":true})"), switched, issues);
    rn::render_settings_from_json(parsed(R"({"low_forms":false})"), switched, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(forms.terrain_lod_distance == 48.0f && override.terrain_lod_distance == 72.0f && high.terrain_lod_distance == 96.0f && switched.terrain_lod_distance == 96.0f);
    const json::Value game = parsed(R"({"quality.low_forms":true})");
    rn::QualityRequest q;
    q.tier = "high";
    q.game_keys = &game;
    const rn::QualityResolution resolved = rn::resolve_quality(q);
    JAGE_CHECK(resolved.issues.empty() && resolved.settings.low_forms && resolved.settings.terrain_lod_distance == 48.0f);
}

JAGE_TEST(quality, occlusion_follows_the_base_tier_unless_the_game_or_player_selects_it) {
    const json::Value custom = parsed(R"({"quality":{"default":"interior","tiers":{"interior":{"base":"medium"}}}})");
    const json::Value game = parsed(R"({"renderer":{"occlusion":"off"}})");
    const json::Value profile = parsed(R"({"renderer":{"occlusion":"on"}})");
    const json::Value command = parsed(R"({"culling.occlusion":"off"})");
    rn::QualityRequest q;
    q.profile = "desktop";
    const auto check = [&](rn::Occlusion want, std::string_view name) {
        const auto result = rn::resolve_quality(q);
        const auto* key = feature(result, "culling.occlusion");
        JAGE_CHECK(result.issues.empty() && result.settings.occlusion == want);
        JAGE_CHECK(key && key->state.state == name);
        rn::RenderSettings settings;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::project_renderer_json(q.project_settings ? *q.project_settings : parsed("{}"), q.profile_settings, q.profile, q.family, q.tier), settings, issues);
        JAGE_CHECK(issues.empty() && settings.occlusion == (q.command_keys ? rn::Occlusion::On : want));
    };
    check(rn::Occlusion::Auto, "auto");
    q.project_settings = &custom;
    check(rn::Occlusion::Auto, "auto");
    q.project_settings = nullptr;
    for (const char* tier : {"low", "deck"}) { q.tier = tier; check(rn::Occlusion::Off, "off"); }
    for (const char* tier : {"medium", "high"}) { q.tier = tier; check(rn::Occlusion::Auto, "auto"); }
    q.project_settings = &game;
    check(rn::Occlusion::Off, "off");
    q.profile_settings = &profile;
    check(rn::Occlusion::On, "on");
    q.command_keys = &command;
    check(rn::Occlusion::Off, "off");
}

// The mobile family resolves to tier low with the low RenderSettings plus the low forms.
JAGE_TEST(quality, the_mobile_family_resolves_to_the_low_tier_with_todays_settings_and_the_low_forms) {
    jage::scene::Project game;
    std::string error;
    JAGE_CHECK(game.open(JAGE_SOURCE_ROOT "/tests/testgame/project", error));
    // the low keys of the mobile family
    const json::Value today = parsed(R"({ "world_label_budget": 256, "world_occlusion_rays": 16, "world_panel_scale": 0.5, "world_panel_mips": false, "world_text_min_pixels": 12, "max_reflection_probes": 8, "reflection_probe_max_resolution": 64, "reflection_probe_atlas_max": 1024, "reflection_probe_atlas_format": "rg11b10",
        "reflection_probe_every_frame": false, "planar_probes": 1, "planar_probe_max_resolution": 512, "requires_depth_texture": false, "requires_opaque_texture": false, "opaque_downsampling": "2x_bilinear", "sh_evaluation": "per_vertex", "max_lights_per_cluster": 8,
        "impostor_frames": 8, "impostor_frame_size": 64, "impostor_blend": false, "impostor_parallax": false, "impostor_march_steps": 0, "hlod_triangle_budget": 2048, "hlod_switch_distance": 384.0,
        "water_weather_tier": "low", "shadow_atlas": 2048, "shadow_level_resolution": 1024, "shadow_filter": 1, "rain_density": 0.5, "vegetation_density": 0.5,
        "texture_mip_limit": 1, "render_scale": 0.75, "terrain_lod_distance": 48.0, "terrain_normal_maps": false, "terrain_mask_maps": false, "terrain_stochastic": false, "terrain_relief": false, "terrain_relief_detail": 1, "terrain_colour_distance": 600.0, "terrain_layer_size": 128, "terrain_sample": "colour",
        "exposure_metering_stride": 4, "ambient_occlusion": "off", "scene_clipmap": "low", "local_shadow_resolution": 256, "local_shadow_atlas": 1024,
        "local_shadow_update_texels": 1048576, "local_shadow_moving_interval": 2, "sun_shadow_update": 8, "depth_normals_prepass": false, "sun_visibility": false, "mesh_lod_threshold": 2.6666667, "shadow_penumbra": "off", "contact_shadows": "off", "skin_scatter": "lookup" })");
    rn::RenderSettings expected;
    std::vector<std::string> issues;
    rn::render_settings_from_json(today, expected, issues);
    for (const char* profile : {"", "desktop"}) {
        rn::QualityRequest q;
        q.project_settings = &game.settings();
        q.profile = profile;
        for (const jage::scene::Profile& p : game.profiles()) if (p.name == profile) q.profile_settings = &p.settings;
        q.family = "mobile";
        q.platform = "android";
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.tier == "low" && r.tier_source == rn::QualitySource::Family && r.issues.empty() && r.settings.low_forms);
        rn::RenderSettings without = r.settings;
        without.low_forms = false;
        JAGE_CHECK(json::write(rn::render_settings_to_json(without)) == json::write(rn::render_settings_to_json(expected)));
        // the decals' Automatic and the soft sprites follow the low forms, never the shader profile
        JAGE_CHECK(rn::decal_technique(rn::DecalSettings{}, r.settings.low_forms) == rn::DecalTechnique::ScreenSpace && !r.settings.requires_depth_texture);
    }
    // the deck profile keeps the low forms and adds camera copies; the project's base keys win over the preset
    const json::Value project = parsed(R"({ "renderer": { "shadow_filter": 3 } })");
    const json::Value deck = parsed("{}");
    rn::RenderSettings d;
    rn::render_settings_from_json(rn::project_renderer_json(project, &deck, "deck"), d, issues);
    JAGE_CHECK(issues.empty() && d.low_forms && d.requires_depth_texture && d.requires_opaque_texture && d.max_lights_per_cluster == 8 && d.shadow_filter == 3 && rn::resolve_quality_tier(project, &deck, "deck", {}).source == rn::TierSource::ProfileName);
}

// The tiers' reflections come with a tier the project or the profile names: a project file without one resolves to the feature list it had, whatever tier runs.
JAGE_TEST(quality, a_project_without_a_tier_keeps_the_reflections_it_had) {
    const json::Value bare = parsed("{}");
    const json::Value before = parsed(R"({ "renderer": { "reflections": "off", "reflection_probe_blending": false, "reflection_probe_box_projection": false } })");
    const auto resolve = [](const json::Value& project, const json::Value* profile_settings, const char* profile, const char* family, const char* tier) {
        rn::QualityRequest q;
        q.project_settings = &project;
        q.profile_settings = profile_settings;
        q.profile = profile; q.family = family; q.tier = tier;
        rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty());
        return r;
    };
    const auto features = [](const rn::QualityResolution& r) {
        std::string list;
        for (const rn::ResolvedFeature& f : r.features) list += std::string(f.key->key) + "=" + f.state.state + "\n";
        return list + json::write(rn::render_settings_to_json(r.settings));
    };
    struct Start { const char *profile, *family, *tier; std::uint32_t atlas; };
    for (const Start& s : {Start{"desktop", "", "", 0}, Start{"desktop", "", "high", 0}, Start{"desktop", "", "medium", 0}, Start{"deck", "", "", 1024}, Start{"low", "", "", 1024}, Start{"desktop", "mobile", "", 1024}}) {
        const rn::QualityResolution now = resolve(bare, nullptr, s.profile, s.family, s.tier);
        JAGE_CHECK(!now.features.empty() && features(now) == features(resolve(before, nullptr, s.profile, s.family, s.tier)));
        JAGE_CHECK(now.settings.reflections == rn::ReflectionsTier::Off && !now.settings.reflection_probe_blending && !now.settings.reflection_probe_box_projection && now.settings.reflection_probe_atlas_max == s.atlas);
    }
    // the project names a tier, on every platform and for every tier a player picks
    const json::Value named = parsed(R"({ "quality": { "default": "high" } })");
    const rn::RenderSettings high = resolve(named, nullptr, "desktop", "", "").settings, medium = resolve(named, nullptr, "desktop", "", "medium").settings, phone = resolve(named, nullptr, "desktop", "mobile", "").settings;
    JAGE_CHECK(high.reflections == rn::ReflectionsTier::Full && high.reflection_probe_blending && high.reflection_probe_box_projection && medium.reflections == rn::ReflectionsTier::Half);
    JAGE_CHECK(phone.reflections == rn::ReflectionsTier::Off && phone.reflection_probe_blending && phone.reflection_probe_atlas_max == 2048);
    // the profile names one, and "auto" names none
    const json::Value profile = parsed(R"({ "quality": { "default": "medium" } })"), automatic = parsed(R"({ "quality": { "default": "auto" } })");
    JAGE_CHECK(resolve(bare, &profile, "desktop", "", "").settings.reflections == rn::ReflectionsTier::Half);
    JAGE_CHECK(resolve(bare, &automatic, "desktop", "", "").settings.reflections == rn::ReflectionsTier::Off);
    // a tier of the project's own reflects as its base does; without a base as before, not as the highest tier
    const json::Value own = parsed(R"({ "quality": { "default": "plain", "tiers": { "plain": { "shadows.filter": 2 }, "calm": { "base": "low" }, "rich": { "base": "high" } } } })");
    const rn::RenderSettings plain = resolve(own, nullptr, "desktop", "", "").settings;
    JAGE_CHECK(plain.reflections == rn::ReflectionsTier::Off && !plain.reflection_probe_blending && !plain.reflection_probe_box_projection && plain.shadow_filter == 2);
    JAGE_CHECK(resolve(own, nullptr, "desktop", "", "calm").settings.reflections == rn::ReflectionsTier::Off && resolve(own, nullptr, "desktop", "", "calm").settings.reflection_probe_blending);
    JAGE_CHECK(resolve(own, nullptr, "desktop", "", "rich").settings.reflections == rn::ReflectionsTier::Full);
    // the feature alone
    const json::Value alone = parsed(R"({ "renderer": { "reflections": "full" } })");
    const rn::RenderSettings one = resolve(alone, nullptr, "desktop", "", "").settings;
    JAGE_CHECK(one.reflections == rn::ReflectionsTier::Full && !one.reflection_probe_blending && !one.reflection_probe_box_projection);
}

JAGE_TEST(quality, deck_defaults_to_scene_copies_and_other_low_tiers_do_not) {
    const json::Value empty = parsed("{}");
    rn::QualityRequest q;
    q.project_settings = &empty;
    q.profile = "deck";
    const rn::QualityResolution deck = rn::resolve_quality(q);
    JAGE_CHECK(deck.issues.empty() && deck.tier == "deck" && deck.settings.low_forms && deck.settings.requires_depth_texture && deck.settings.requires_opaque_texture);
    JAGE_CHECK(std::fabs(deck.settings.render_scale - 0.75f) < 1e-6f);
    q.profile = "low";
    const rn::QualityResolution low = rn::resolve_quality(q);
    JAGE_CHECK(low.issues.empty() && low.tier == "low" && low.settings.low_forms && !low.settings.requires_depth_texture && !low.settings.requires_opaque_texture);
    q.profile = {};
    q.family = "mobile";
    const rn::QualityResolution mobile = rn::resolve_quality(q);
    JAGE_CHECK(mobile.issues.empty() && mobile.tier == "low" && !mobile.settings.requires_depth_texture && !mobile.settings.requires_opaque_texture);

    const json::Value override = parsed(R"({"quality":{"tiers":{"deck":{"requires_depth_texture":false,"requires_opaque_texture":false}}}})");
    q.project_settings = &override;
    q.profile = "deck";
    q.family = {};
    const rn::QualityResolution disabled = rn::resolve_quality(q);
    JAGE_CHECK(disabled.issues.empty() && disabled.tier == "deck" && !disabled.settings.requires_depth_texture && !disabled.settings.requires_opaque_texture);
}

// Project tiers, the profile's tier list, default and keys, and the order of the layers.
// A default tier the profile does not offer moves to the nearest offered one; a tier block refuses a key without a setting.
JAGE_TEST(quality, a_default_the_profile_does_not_offer_moves_to_the_nearest_offered_tier) {
    const json::Value empty = parsed("{}");
    const json::Value upper = parsed(R"({ "quality": { "tiers": ["medium", "high"] } })");
    const json::Value lower = parsed(R"({ "quality": { "tiers": ["low"] } })");
    JAGE_CHECK(rn::resolve_quality_tier(empty, &upper, "desktop", "mobile").name == "medium");
    JAGE_CHECK(rn::resolve_quality_tier(empty, &upper, "deck", "").name == "medium");
    JAGE_CHECK(rn::resolve_quality_tier(empty, &lower, "desktop", "").name == "low");
    JAGE_CHECK(rn::resolve_quality_tier(empty, &upper, "desktop", "mobile", "low").name == "low");  // a request is never moved
    const json::Value outside = parsed(R"({ "quality": { "default": "low", "tiers": ["medium", "high"] } })");
    JAGE_CHECK(rn::quality_issues(empty, &outside).size() == 1);
    const json::Value keys = parsed(R"({ "quality": { "tiers": { "low": { "ao.ssao": "absent", "shadows.filter": 1 } } } })");
    const std::vector<std::string> issues = rn::quality_issues(keys, nullptr);
    JAGE_CHECK(issues.size() == 1 && issues[0].find("ao.ssao") != std::string::npos);
    // the matrix takes --tiers
    jage::platform::ProcessResult res;
    const std::string_view args[] = {"quality", "matrix", "--out", "quality-tiers-option", "--scenes", "no-such-scene", "--tiers", "low"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
    JAGE_CHECK(res.stdout_text.find("unknown option") == std::string::npos && res.stderr_text.find("unknown option") == std::string::npos);
    // a component key takes its off-state only: the matrix would test the off-state under the asked state's name
    const std::string_view component[] = {"quality", "matrix", "--out", "quality-component-state", "--scenes", "weather-stage", "--keys", "weather.clouds=volumetric"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, component, res, 2));
    JAGE_CHECK((res.stdout_text + res.stderr_text).find("is a component key") != std::string::npos);
    // a range written high..low takes every state inside it; the component key after it stops the run
    const std::string_view descending[] = {"quality", "matrix", "--out", "quality-descending-state", "--scenes", "weather-stage", "--keys", "exposure.metering_stride=2,weather.clouds=volumetric"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, descending, res, 2));
    JAGE_CHECK((res.stdout_text + res.stderr_text).find("invalid state for exposure.metering_stride") == std::string::npos);
    JAGE_CHECK((res.stdout_text + res.stderr_text).find("is a component key") != std::string::npos);
}

// A tier never picks a state under a key's floor; the engine's presets keep every floor; a renderer object may, and the report warns.
JAGE_TEST(quality, tier_blocks_under_a_floor_are_refused_and_the_report_warns_of_debug_states) {
    for (const std::string_view tier : rn::kQualityTiers) {
        const json::Value preset = rn::quality_preset(tier);
        for (const auto& [key, value] : preset.as_object()) {
            const rn::RenderFeatureKey* k = rn::render_feature_key_of_setting(key);
            JAGE_CHECK(k != nullptr && !rn::render_feature_state_under_floor(*k, value.type() == json::Type::String ? value.as_string() : json::write_line(value).substr(0, json::write_line(value).find_first_of(" \n"))));
        }
    }
    const json::Value project = parsed(R"({ "quality": { "tiers": { "low": { "shadow_atlas": 1024, "shadows.enabled": false, "max_reflection_probes": 0, "shadow_filter": 0 },
        "night": { "base": "low", "reflections.max_probes": 1, "shadows.sun": "floor", "shadows.local_resolution": 256, "shadows.atlas": 2048, "shadow_levels": 2 } } } })");
    const json::Value profile = parsed(R"({ "quality": { "keys": { "high": { "light_fold": false, "post": false, "shadows.local_atlas": 0, "lights.additional": "per_vertex" } } } })");
    const std::vector<std::string> issues = rn::quality_issues(project, &profile);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.size() == 7);
    for (const char* k : {"shadow_atlas = 1024", "shadows.enabled = false", "max_reflection_probes = 0", "light_fold = false", "post = false", "shadows.local_atlas = 0", "lights.additional = per_vertex"})
        JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [&](const std::string& i) { return i.find(k) != std::string::npos; }));
    const rn::RenderFeatureKey* additional = rn::find_render_feature_key("lights.additional");
    JAGE_CHECK(additional != nullptr && rn::render_feature_state_under_floor(*additional, "disabled") && rn::render_feature_state_under_floor(*additional, "per_vertex") &&
               !rn::render_feature_state_under_floor(*additional, "per_pixel"));
    // a debug state in another JSON type: 0 or null for false is refused for its type, and the renderer object does not read it as false
    const json::Value typed = parsed(R"({ "quality": { "tiers": { "low": { "shadows.enabled": 0, "post.enabled": null, "lights.fold": 0 } } } })");
    const std::vector<std::string> typed_issues = rn::quality_issues(typed, nullptr);
    for (const std::string& i : typed_issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(typed_issues.size() == 3 && typed_issues[0].find("key shadows.enabled takes true or false, not 0") != std::string::npos);
    rn::RenderSettings untouched;
    std::vector<std::string> read_issues;
    rn::render_settings_from_json(parsed(R"({ "shadows": 0, "post": null })"), untouched, read_issues);
    JAGE_CHECK(untouched.shadows && untouched.post && read_issues.size() == 2);
    // a number under a numeric floor, whatever its value
    const rn::RenderFeatureKey* atlas = rn::find_render_feature_key("shadows.atlas");
    const rn::RenderFeatureKey* cascades = rn::find_render_feature_key("shadows.levels");
    JAGE_CHECK(atlas != nullptr && rn::render_feature_state_under_floor(*atlas, "512") && rn::render_feature_state_under_floor(*atlas, "1536") && !rn::render_feature_state_under_floor(*atlas, "4096"));
    JAGE_CHECK(cascades != nullptr && rn::render_feature_state_under_floor(*cascades, "0") && rn::render_feature_state_under_floor(*cascades, "1.5") && !rn::render_feature_state_under_floor(*cascades, "2"));
    // the renderer object is no tier: the debug state resolves and the report warns
    const json::Value debug = parsed(R"({ "renderer": { "shadows": false } })");
    rn::QualityRequest q;
    q.project_settings = &debug;
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty() && !r.settings.shadows);
    const json::Value report = rn::quality_report_json(r, q);
    const json::Array& warnings = report.find("warnings")->as_array();
    JAGE_CHECK(warnings.size() == 1 && warnings[0].as_string().find("shadows.enabled = false is under its tier floor") != std::string::npos);
    JAGE_CHECK(rn::quality_report_text(r, q).find("warning: shadows.enabled = false") != std::string::npos);
}

// A setting that is on names the feature it lacks: once chosen by the tier, once by somebody; off, listed under either name or switched off by its key, none.
JAGE_TEST(quality, a_setting_that_is_on_without_its_feature_is_named) {
    const auto named = [](const char* project_text, const char* tier, const char* command_text) {
        const json::Value project = parsed(project_text), command = parsed(command_text);
        rn::QualityRequest q;
        q.project_settings = &project;
        q.command_keys = &command;
        q.tier = tier;
        const rn::QualityResolution r = rn::resolve_quality(q);
        std::string out;
        for (const rn::UnlistedFeature& u : rn::settings_without_feature(r))
            out += std::string(rn::unlisted_setting_name(u)) + "=" + u.state + ":" + std::string(u.type) + (u.chosen ? "!" : "") + " ";
        const bool warns = rn::quality_report_text(r, q).find("does nothing: settings.renderer.features lists no") != std::string::npos;
        JAGE_CHECK(warns == (out.find('!') != std::string::npos));
        return out;
    };
    JAGE_CHECK(named("{}", "medium", "{}") == "ambient_occlusion=half:AmbientOcclusion ");
    JAGE_CHECK(named("{}", "low", "{}").empty());
    JAGE_CHECK(named(R"({ "renderer": { "ambient_occlusion": "full" } })", "medium", "{}") == "ambient_occlusion=full:AmbientOcclusion! ");
    JAGE_CHECK(named(R"({ "renderer": { "ambient_occlusion": "off" } })", "high", "{}").empty());
    JAGE_CHECK(named("{}", "low", R"({ "decals.technique": "DBuffer" })") == "decals.technique=DBuffer:Decal! ");
    for (const char* type : {"AmbientOcclusion", "ScreenSpaceAmbientOcclusion"}) {
        const std::string listed = std::string(R"({ "renderer": { "features": [ { "type": ")") + type + R"(" } ] } })";
        JAGE_CHECK(named(listed.c_str(), "high", "{}").empty() && named(listed.c_str(), "high", R"({ "ao.ssao": "absent" })").empty());
        // the registry's key sees the entry under either name, and its off-state takes it out of the list
        const json::Value project = parsed(listed.c_str()), command = parsed(R"({ "ao.ssao": "absent" })");
        rn::QualityRequest q;
        q.project_settings = &project;
        JAGE_CHECK(feature(rn::resolve_quality(q), "ao.ssao")->state.state == "present");
        q.command_keys = &command;
        JAGE_CHECK(rn::listed_feature(rn::resolve_quality(q).renderer, "AmbientOcclusion") == nullptr);
    }
}

// Both names of one feature in a list: a key reaches both entries, and one that draws is what the state says.
JAGE_TEST(quality, a_project_that_lists_both_names_of_a_feature_has_them_switched_together) {
    const auto resolved = [](const char* first_active, const char* keys) {
        const json::Value project = parsed((std::string(R"({ "renderer": { "features": [ { "type": "AmbientOcclusion", "active": )") + first_active + R"( }, { "type": "ScreenSpaceAmbientOcclusion" }, { "type": "Decal" } ] } })").c_str());
        const json::Value command = parsed(keys);
        rn::QualityRequest q;
        q.project_settings = &project;
        q.command_keys = &command;
        return rn::resolve_quality(q);
    };
    const auto drawing = [](const rn::QualityResolution& r) {
        int n = 0;
        for (const json::Value& f : r.renderer.find("features")->as_array()) if (rn::is_feature_entry(f, "AmbientOcclusion") && rn::feature_entry_active(f)) ++n;
        return n;
    };
    JAGE_CHECK(feature(resolved("false", "{}"), "ao.ssao")->state.state == "present" && drawing(resolved("false", "{}")) == 1);
    const rn::QualityResolution absent = resolved("true", R"({ "ao.ssao": "absent" })");
    JAGE_CHECK(rn::listed_feature(absent.renderer, "AmbientOcclusion") == nullptr && absent.renderer.find("features")->as_array().size() == 1);
    const rn::QualityResolution inactive = resolved("true", R"({ "ao.ssao": "inactive" })");
    JAGE_CHECK(drawing(inactive) == 0 && inactive.renderer.find("features")->as_array().size() == 3);
    JAGE_CHECK(drawing(resolved("false", R"({ "ao.ssao": "present" })")) == 1);
    // the switch in a run takes both out of the renderer
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    const std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rn::Renderer rnd(*dev);
    const json::Value project = parsed(R"({ "renderer": { "features": [ { "type": "AmbientOcclusion" }, { "type": "ScreenSpaceAmbientOcclusion" } ] } })");
    rn::RenderSettings settings;
    std::vector<std::string> issues;
    JAGE_CHECK(rn::apply_renderer_json(rnd, *project.find("renderer"), {}, settings, issues) && rnd.features().size() == 2);
    rn::QualityRequest q;
    q.project_settings = &project;
    rn::QualitySettings run;
    run.configure(q, {}, {});
    JAGE_CHECK(run.set("ao.ssao", "absent", rn::QualitySource::Game) && run.frame_boundary(&rnd, {}) && rnd.features().empty());
}

// One line a run, however often a key is set, and the way it names is one that helps: a tier's own list replaces the project's.
JAGE_TEST(quality, a_setting_without_its_feature_is_said_once_in_a_run) {
    struct Capture { std::vector<std::string> said; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.subsystem == "quality" && (d.message.find("does nothing") != std::string_view::npos || d.message.find("runs twice") != std::string_view::npos)) c->said.emplace_back((d.severity == jage::core::Severity::Warning ? "warning: " : "note: ") + std::string(d.message));
        else if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    const auto run = [&](const char* project_text) {
        cap.said.clear();
        const json::Value project = parsed(project_text);
        rn::QualityRequest q;
        q.project_settings = &project;
        q.tier = "high";
        rn::QualitySettings settings;
        settings.configure(q, {}, {});
        JAGE_CHECK(settings.set("aa.msaa", "2", rn::QualitySource::Game) && settings.set("aa.msaa", "4", rn::QualitySource::Game));
        for (const std::string& line : cap.said) std::printf("    %s\n", line.c_str());
        return cap.said.size() == 1 ? cap.said.front() : std::string();
    };
    const std::string own = run(R"({ "renderer": { "ambient_occlusion": "full" } })");
    JAGE_CHECK(own.starts_with("warning: ambient_occlusion is on and does nothing: settings.renderer.features lists no AmbientOcclusion") && own.find("renderer_features.add") != std::string::npos);
    const std::string tier = run(R"({ "renderer": { "features": [ { "type": "AmbientOcclusion" } ] }, "quality": { "tiers": { "high": { "features": [] } } } })");
    JAGE_CHECK(tier.starts_with("note: ambient_occlusion") && tier.find("settings.quality.tiers.high.features lists no AmbientOcclusion") != std::string::npos && tier.find("renderer_features.add") == std::string::npos);
    JAGE_CHECK(run(R"({ "renderer": { "ambient_occlusion": "off" } })").empty() && cap.said.empty());
    // both names of one feature, both active
    const std::string twice = run(R"({ "renderer": { "features": [ { "type": "AmbientOcclusion" }, { "type": "ScreenSpaceAmbientOcclusion" } ] } })");
    JAGE_CHECK(twice.starts_with("warning: settings.renderer.features lists AmbientOcclusion and ScreenSpaceAmbientOcclusion"));
    JAGE_CHECK(run(R"({ "renderer": { "features": [ { "type": "AmbientOcclusion" }, { "type": "ScreenSpaceAmbientOcclusion", "active": false } ] } })").empty() && cap.said.empty());
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
}

// The light shafts are a registry key: a command line switches them off, and the grids are the tiers'.
JAGE_TEST(quality, the_fog_lights_key_switches_the_lamps_in_the_fog) {
    const json::Value command = parsed(R"({ "fog.local_lights": "off" })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty() && r.settings.fog_lights == rn::FogLightsMode::Off && rn::RenderSettings{}.fog_lights == rn::FogLightsMode::Auto);
    JAGE_CHECK(rn::renderer_key_source(r, "fog_lights") == rn::QualitySource::CommandLine);
}
JAGE_TEST(quality, the_light_shafts_key_switches_them_off_and_the_tiers_pick_the_grid) {
    const json::Value command = parsed(R"({ "weather.light_shafts": false })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    for (const std::string& i : r.issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(r.issues.empty() && !r.settings.light_shafts && rn::RenderSettings{}.light_shafts);
    JAGE_CHECK(rn::renderer_key_source(r, "light_shafts") == rn::QualitySource::CommandLine);
    const auto* key = rn::find_render_feature_key("weather.light_shafts");
    JAGE_CHECK(key != nullptr && key->depends == "weather.tier");
    const rn::LightShaftsGrid high = rn::light_shafts_grid(2), medium = rn::light_shafts_grid(1), low = rn::light_shafts_grid(0);
    JAGE_CHECK(high.froxels() == 160u * 90u * 64u && high.tiles == 8 && high.rows() == 8);
    JAGE_CHECK(medium.froxels() == 80u * 45u * 32u && medium.rows() == 4 && low.froxels() == 0 && low.rows() == 0);
    JAGE_CHECK(rn::light_shafts_taps(2) == 2 && rn::light_shafts_taps(0) == 0);
}

JAGE_TEST(quality, the_triangle_budget_is_an_opt_in_frame_setting) {
    rn::QualityRequest q;
    JAGE_CHECK(rn::resolve_quality(q).settings.triangle_budget == 0);
    const auto command = parsed(R"({"lod.triangle_budget":24000000})");
    q.command_keys = &command;
    const auto result = rn::resolve_quality(q);
    JAGE_CHECK(result.issues.empty() && result.settings.triangle_budget == 24000000);
    JAGE_CHECK(rn::renderer_key_source(result, "triangle_budget") == rn::QualitySource::CommandLine);
    std::string why;
    JAGE_CHECK(!rn::validate_quality_value("lod.triangle_budget", json::Value(-1), why));
}

JAGE_TEST(quality, display_keys_resolve_for_the_player_and_reject_invalid_values) {
    const auto command = parsed(R"({"display.output":"scrgb","display.paper_white":160})");
    rn::QualityRequest q;
    q.command_keys = &command;
    const auto result = rn::resolve_quality(q);
    JAGE_CHECK(result.issues.empty());
    JAGE_CHECK(result.settings.output_mode == jage::rhi::OutputMode::ScRGB && result.settings.paper_white == 160.0f);
    JAGE_CHECK(rn::renderer_key_source(result, "output_mode") == rn::QualitySource::CommandLine);
    std::string why;
    JAGE_CHECK(!rn::validate_quality_value("display.output", json::Value("pq"), why));
    JAGE_CHECK(!rn::validate_quality_value("display.paper_white", json::Value(501), why));
    JAGE_CHECK(!rn::validate_quality_value("display.paper_white", json::Value(79), why));
}

// The clouds' switches are registry keys (manual 38, "Switches"): weather.clouds takes off over the component, the five parts switch off
// from a command line, a state outside their own is refused.
JAGE_TEST(quality, the_cloud_switches_are_registry_keys) {
    const json::Value command = parsed(R"({ "weather.clouds": "off", "weather.cloud_detail": false, "weather.cloud_near": false, "weather.cloud_alto": false,
        "weather.cloud_cirrus": false, "weather.cloud_far_deck": false, "weather.cloud_shadows": false })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    for (const std::string& i : r.issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(r.issues.empty() && r.settings.quality_clouds == 3);
    JAGE_CHECK(!r.settings.cloud_detail && !r.settings.cloud_near && !r.settings.cloud_alto && !r.settings.cloud_cirrus && !r.settings.cloud_far_deck && !r.settings.cloud_shadows);
    for (const char* key : {"cloud_detail", "cloud_near", "cloud_alto", "cloud_cirrus", "cloud_far_deck", "cloud_shadows"}) JAGE_CHECK(rn::renderer_key_source(r, key) == rn::QualitySource::CommandLine);
    std::string why;
    JAGE_CHECK(!rn::validate_quality_value("weather.clouds", json::Value("shell"), why) && rn::validate_quality_value("weather.clouds", json::Value("off"), why));
    JAGE_CHECK(!rn::validate_quality_value("weather.cloud_detail", json::Value(2), why));
}

// The cloud march, cloud history, full-resolution clouds and water surface detail are registry keys with their tier floors.
JAGE_TEST(quality, the_cloud_and_water_surface_keys_take_their_states_and_keep_their_floors) {
    const json::Value command = parsed(R"({ "weather.cloud_march_divisor": 4, "weather.cloud_march_steps": 24, "weather.cloud_history_divisor": 2,
        "water.surface_detail": "low", "weather.clouds_full_resolution": true })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    for (const std::string& i : r.issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(r.issues.empty());
    JAGE_CHECK(r.settings.cloud_march_divisor == 4 && r.settings.cloud_march_steps == 24 && r.settings.cloud_history_divisor == 2);
    JAGE_CHECK(r.settings.water_surface_detail == rn::WaterSurfaceDetail::Low && r.settings.clouds_full_resolution);
    for (const char* setting : {"cloud_march_divisor", "cloud_march_steps", "cloud_history_divisor", "water_surface_detail", "clouds_full_resolution"})
        JAGE_CHECK(rn::renderer_key_source(r, setting) == rn::QualitySource::CommandLine);
    std::string why;
    const auto takes = [&](std::string_view key, const json::Value& value) { return rn::validate_quality_value(key, value, why); };
    JAGE_CHECK(!takes("weather.cloud_march_divisor", json::Value(3)));
    JAGE_CHECK(!takes("weather.cloud_march_steps", json::Value(5)) && !takes("weather.cloud_march_steps", json::Value(129)));
    JAGE_CHECK(takes("weather.cloud_march_steps", json::Value(0)) && takes("weather.cloud_march_steps", json::Value(8)));
    JAGE_CHECK(!takes("weather.cloud_history_divisor", json::Value(4)) && !takes("water.surface_detail", json::Value("medium")));
    const json::Value under = parsed(R"({ "quality": { "tiers": { "low": { "cloud_march_divisor": 8, "cloud_march_steps": 16 } } } })");
    const json::Value floor = parsed(R"({ "quality": { "tiers": { "low": { "cloud_march_divisor": 4, "cloud_march_steps": 24 } } } })");
    JAGE_CHECK(rn::quality_issues(under, nullptr).size() == 2 && rn::quality_issues(floor, nullptr).empty());
    const rn::RenderFeatureKey* steps = rn::find_render_feature_key("weather.cloud_march_steps");
    JAGE_CHECK(steps != nullptr && !rn::render_feature_state_under_floor(*steps, "0") && rn::render_feature_state_under_floor(*steps, "23"));
}

JAGE_TEST(quality, exposure_metering_stride_accepts_its_descending_range_and_keeps_its_floor) {
    std::string why;
    const auto takes = [&](const json::Value& value) { return rn::validate_quality_value("exposure.metering_stride", value, why); };
    JAGE_CHECK(takes(json::Value(1)) && takes(json::Value(2)) && takes(json::Value(4)) && takes(json::Value(16)));
    JAGE_CHECK(!takes(json::Value(0)) && !takes(json::Value(17)) && !takes(json::Value(2.5)));
    const json::Value command = parsed(R"({ "exposure.metering_stride": 2 })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty() && r.settings.exposure_metering_stride == 2);
    JAGE_CHECK(rn::renderer_key_source(r, "exposure_metering_stride") == rn::QualitySource::CommandLine);
    const json::Value under = parsed(R"({ "quality": { "tiers": { "low": { "exposure_metering_stride": 5 } } } })");
    const json::Value floor = parsed(R"({ "quality": { "tiers": { "low": { "exposure_metering_stride": 4 } } } })");
    JAGE_CHECK(rn::quality_issues(under, nullptr).size() == 1 && rn::quality_issues(floor, nullptr).empty());
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("exposure.metering_stride");
    JAGE_CHECK(key != nullptr && !rn::render_feature_state_under_floor(*key, "1") && !rn::render_feature_state_under_floor(*key, "4"));
    JAGE_CHECK(key != nullptr && rn::render_feature_state_under_floor(*key, "5") && rn::render_feature_state_under_floor(*key, "16"));
}

JAGE_TEST(quality, cloud_march_steps_invalid_state_names_zero_or_eight_to_128) {
    std::string why;
    JAGE_CHECK(!rn::validate_quality_value("weather.cloud_march_steps", json::Value(5), why));
    JAGE_CHECK(why == "quality: invalid state for weather.cloud_march_steps; expected 0, or 8 to 128");
    JAGE_CHECK(!rn::validate_quality_value("weather.cloud_march_steps", json::Value(129), why));
    JAGE_CHECK(why == "quality: invalid state for weather.cloud_march_steps; expected 0, or 8 to 128");
    JAGE_CHECK(!rn::validate_quality_value("weather.cloud_march_steps", json::Value(-1), why));
    JAGE_CHECK(why == "quality: invalid state for weather.cloud_march_steps; expected 0, or 8 to 128");
    JAGE_CHECK(rn::validate_quality_value("weather.cloud_march_steps", json::Value(0), why));
    JAGE_CHECK(rn::validate_quality_value("weather.cloud_march_steps", json::Value(8), why));
    JAGE_CHECK(rn::validate_quality_value("weather.cloud_march_steps", json::Value(128), why));
}

JAGE_TEST(quality, a_project_adds_and_overrides_tiers_and_a_profile_picks_and_lists_them) {
    const json::Value project = parsed(R"({ "renderer": { "msaa": 8 }, "quality": { "default": "medium",
        "tiers": { "medium": { "shadows.filter": 2 }, "night": { "base": "low", "lights.cluster_cap": 16, "max_reflection_probes": 4 } } } })");
    const json::Value profile = parsed(R"({ "renderer": { "max_reflection_probes": 2 }, "quality": { "default": "night", "tiers": ["low", "night"], "keys": { "night": { "aa.msaa": 2 } } } })");
    const std::vector<std::string> all = rn::quality_tier_names(project, nullptr);
    JAGE_CHECK(all == std::vector<std::string>({"low", "deck", "medium", "high", "night"}) && rn::quality_tier_names(project, &profile) == std::vector<std::string>({"low", "night"}));
    JAGE_CHECK(rn::quality_issues(project, &profile).empty());
    rn::QualityRequest q;
    q.project_settings = &project;
    const rn::QualityResolution base = rn::resolve_quality(q);
    JAGE_CHECK(base.tier == "medium" && base.tier_source == rn::QualitySource::Project && base.settings.shadow_filter == 2 && base.settings.shadow_atlas == 2048 && base.settings.msaa == 8);
    q.family = "mobile";
    JAGE_CHECK(rn::resolve_quality(q).tier == "low");  // the family over the project's default
    q.family = {};
    q.profile = "pc";
    q.profile_settings = &profile;
    const rn::QualityResolution night = rn::resolve_quality(q);
    JAGE_CHECK(night.tier == "night" && night.tier_source == rn::QualitySource::Profile && night.issues.empty());
    JAGE_CHECK(night.settings.max_lights_per_cluster == 16 && feature(night, "lights.cluster_cap")->state.source == rn::QualitySource::ProjectTier);
    JAGE_CHECK(night.settings.msaa == 2 && feature(night, "aa.msaa")->state.source == rn::QualitySource::ProfileTier);
    JAGE_CHECK(night.settings.max_reflection_probes == 2 && feature(night, "reflections.max_probes")->state.source == rn::QualitySource::Profile);
    JAGE_CHECK(night.settings.sh_evaluation == rn::ShEvaluation::PerVertex && night.settings.low_forms && feature(night, "gi.ambient_eval")->state.source == rn::QualitySource::Tier);
    q.tier = "high";
    JAGE_CHECK(rn::resolve_quality(q).issues.size() == 1);  // not one of the profile's tiers
    const json::Value bad = parsed(R"({ "quality": { "tiers": { "low": { "base": "high" }, "x": 3 }, "default": "ultra", "level": 1 } })");
    JAGE_CHECK(rn::quality_issues(bad, nullptr).size() == 4);
}

// A quality document may carry a list of levels, the index of the current one and the platform defaults next to the tiers.
JAGE_TEST(quality, a_quality_document_with_levels_current_and_platform_default_has_no_issue) {
    const json::Value doc = parsed(R"({ "quality": { "levels": [ { "name": "Low" }, { "name": "High" } ], "current": 1, "platform_default": { "Standalone": 1 } } })");
    JAGE_CHECK(rn::quality_issues(doc, nullptr).empty());
}

JAGE_TEST(quality, an_unknown_member_next_to_levels_current_and_platform_default_is_still_an_issue) {
    const json::Value doc = parsed(R"({ "quality": { "levels": [], "current": 0, "platform_default": {}, "extra": 1 } })");
    const std::vector<std::string> issues = rn::quality_issues(doc, nullptr);
    JAGE_CHECK(issues.size() == 1 && issues[0].find("unknown member extra") != std::string::npos);
}

// The coherent-image checks of the quality matrix on synthetic frames: each rule has a defect that it alone catches.
JAGE_TEST(quality, each_coherence_bound_fails_on_its_own_defect) {
    constexpr std::uint32_t w = 320, h = 180;
    const auto frame = [](float v) { return std::vector<float>(static_cast<std::size_t>(w) * h * 4, v); };
    const auto tile = [](std::vector<float>& img, std::uint32_t tx, std::uint32_t ty, float v, std::uint32_t rows = 10) {
        for (std::uint32_t y = ty * 10; y < ty * 10 + rows; ++y)
            for (std::uint32_t x = tx * 10; x < tx * 10 + 10; ++x)
                for (std::size_t k = 0; k < 3; ++k) img[(static_cast<std::size_t>(y) * w + x) * 4 + k] = v;
    };
    const auto every_64th = [](std::vector<float> img, float v) {
        for (std::size_t i = 0; i < img.size() / 4; i += 64) for (std::size_t k = 0; k < 3; ++k) img[i * 4 + k] = v;
        return img;
    };
    std::vector<float> full = frame(0.5f);
    tile(full, 3, 3, 0.0f);
    const rn::CoherenceBounds b;
    const rn::CoherenceCheck same = rn::check_coherence(full, full, w, h, b);
    JAGE_CHECK(same.pass && same.failed == 0 && same.lit_tiles == 575 && same.dark_tiles == 1 && same.mean_ratio == 1);
    const auto only = [&](const std::vector<float>& f, const std::vector<float>& off, std::uint32_t rule) {
        const rn::CoherenceCheck c = rn::check_coherence(f, off, w, h, b);
        if (c.failed != rule) std::printf("    rule %u: failed %u (%s)\n", rule, c.failed, c.why.c_str());
        return !c.pass && c.failed == rule;
    };
    std::vector<float> nan = full;
    nan[1003] = std::numeric_limits<float>::quiet_NaN();  // an alpha: no luminance changes
    JAGE_CHECK(only(full, nan, rn::kRuleNonfinite));
    JAGE_CHECK(only(frame(0.0f), frame(0.0f), rn::kRuleFullImage));
    JAGE_CHECK(only(nan, full, rn::kRuleFullImage));
    JAGE_CHECK(only(full, every_64th(full, 0.0f), rn::kRuleBlack));
    std::vector<float> dim = full;
    for (float& v : dim) v *= 0.7f;
    JAGE_CHECK(only(full, dim, rn::kRuleMean));
    std::vector<float> bright = full;
    for (float& v : bright) v *= 1.3f;
    JAGE_CHECK(only(full, bright, rn::kRuleMean));
    JAGE_CHECK(only(full, every_64th(full, 1.5f), rn::kRuleClip));
    std::vector<float> missing = full;
    tile(missing, 10, 5, 0.1f);
    JAGE_CHECK(only(full, missing, rn::kRuleMissing));
    rn::CoherenceBounds removes = b;
    removes.removes_light = true;
    JAGE_CHECK(rn::check_coherence(full, missing, w, h, removes).pass);
    std::vector<float> leak = full;
    tile(leak, 3, 3, 0.2f);
    JAGE_CHECK(only(full, leak, rn::kRuleLeak));
    std::vector<float> hole = full;
    tile(hole, 20, 10, 0.0f, 4);
    JAGE_CHECK(only(full, hole, rn::kRuleTileBlack));
    std::vector<float> wall = full;
    tile(wall, 25, 12, 0.05f);
    std::vector<float> lit_wall = wall;
    tile(lit_wall, 25, 12, 0.5f);
    JAGE_CHECK(only(wall, lit_wall, rn::kRuleBrighten));
    // a key whose off-state draws the same image: three percent darker passes the default bounds, not these
    std::vector<float> slightly = full;
    for (float& v : slightly) v *= 0.97f;
    JAGE_CHECK(rn::check_coherence(full, slightly, w, h, b).pass && !rn::check_coherence(full, slightly, w, h, rn::same_image_bounds()).pass);
    JAGE_CHECK(rn::check_coherence(full, full, w, h, rn::same_image_bounds()).pass);
    // the fold's and post.effects' own acceptance: 0.82 of the mean passes the default bounds, not these; nor a clipped pixel more
    std::vector<float> dimmer = full;
    for (float& v : dimmer) v *= 0.82f;
    JAGE_CHECK(rn::check_coherence(full, dimmer, w, h, b).pass && !rn::check_coherence(full, dimmer, w, h, rn::coherence_bounds_of(*rn::find_render_feature_key("lights.cluster_cap"))).pass);
    std::vector<float> clipped = full;
    for (std::size_t i = 0; i < 200; ++i) clipped[i * 4] = 1.0f;
    JAGE_CHECK(rn::check_coherence(full, clipped, w, h, b).pass && !rn::check_coherence(full, clipped, w, h, rn::coherence_bounds_of(*rn::find_render_feature_key("post.effects"))).pass);
    // the occlusion's off-state: a crease taking 0.44 of the mean back passes, a tile rising by 0.9 of it or a frame a third brighter does not
    const rn::CoherenceBounds occlusion = rn::coherence_bounds_of(*rn::find_render_feature_key("ao.ssao"));
    std::vector<float> crease = wall;
    tile(crease, 25, 12, 0.27f);
    JAGE_CHECK(!rn::check_coherence(wall, crease, w, h, b).pass && rn::check_coherence(wall, crease, w, h, occlusion).pass);
    JAGE_CHECK(!rn::check_coherence(wall, lit_wall, w, h, occlusion).pass && !rn::check_coherence(full, bright, w, h, occlusion).pass);
}

// A room merged into one mesh walls the point inside it as separate walls do; a terrain-sized mesh holding the point does not.
JAGE_TEST(quality, a_room_merged_into_one_mesh_is_closed_and_a_terrain_is_not) {
    const jage::schema::Vec3 at{0, 1.5f, 0};
    const rn::RoomBox room{rn::Mat4{}, {-4, 0, -4}, {4, 3, 4}, {8, 3, 8}};
    JAGE_CHECK(rn::closed_by_boxes(at, std::span<const rn::RoomBox>(&room, 1)));
    const rn::RoomBox terrain{rn::Mat4{}, {-100, -5, -100}, {100, 5, 100}, {200, 10, 200}};
    JAGE_CHECK(!rn::closed_by_boxes(at, std::span<const rn::RoomBox>(&terrain, 1)));
    // separate walls with an open roof: the upward ray leaves
    std::vector<rn::RoomBox> walls;
    for (const float x : {-4.1f, 4.1f}) walls.push_back({rn::Mat4{}, {x - 0.1f, 0, -4}, {x + 0.1f, 3, 4}, {0.2f, 3, 8}});
    for (const float z : {-4.1f, 4.1f}) walls.push_back({rn::Mat4{}, {-4, 0, z - 0.1f}, {4, 3, z + 0.1f}, {8, 3, 0.2f}});
    walls.push_back({rn::Mat4{}, {-4, -0.2f, -4}, {4, 0, 4}, {8, 0.2f, 8}});
    JAGE_CHECK(!rn::closed_by_boxes(at, walls));
    walls.push_back({rn::Mat4{}, {-4, 3, -4}, {4, 3.2f, 4}, {8, 0.2f, 8}});
    JAGE_CHECK(rn::closed_by_boxes(at, walls));
}

JAGE_TEST(quality, matrix_keeps_both_full_size_stills_and_the_frame_timer_for_a_passing_case) {
    if (!jage::test::require_native_backend("matrix stills")) return;
    namespace pf = jage::platform;
    const jage::test::TempDir temp("matrix-stills");
    const std::string out = pf::join(temp.path(), "report"), stills = pf::join(temp.path(), "pairs");
    const std::string_view args[] = {"quality", "matrix", "--out", out, "--stills", stills, "--scenes", "test-scene", "--profiles", "desktop",
                                     "--tiers", "medium", "--keys", "lights.cluster_cap=32,lod.mesh_threshold=2048,terrain.layer_size", "--size", "320x180", "--frames", "12"};
    pf::ProcessResult run;
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, run)) { JAGE_CHECK(false); return; }
    for (const char* key : {"lights.cluster_cap", "lod.mesh_threshold"}) for (const char* side : {"full", "variant"}) {
        const std::string name = std::string("test-scene-desktop-medium-") + key + "-" + side + ".png";
        std::vector<std::uint8_t> png;
        JAGE_CHECK(pf::read_file(pf::join(stills, name), png));
        constexpr std::uint8_t header[] = {'I', 'H', 'D', 'R', 0, 0, 1, 64, 0, 0, 0, 180};
        JAGE_CHECK(png.size() >= 24 && std::equal(header, header + 12, png.begin() + 12));
    }
    std::string csv;
    JAGE_CHECK(pf::read_text(pf::join(out, "table.csv"), csv));
    JAGE_CHECK(csv.contains(",gpu_ms_median,") && csv.contains(",gpu_frame_ms_median\n") && csv.contains(",32,pass,"));
    JAGE_CHECK(csv.contains(",lod.mesh_threshold,") && !csv.contains(",terrain.layer_size,"));
    const auto dev = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    if (!dev) { JAGE_CHECK(false); return; }
    const bool timed = dev->capabilities().timestamps || dev->capabilities().frame_gpu_span;
    std::string_view rows(csv);
    std::size_t count = 0;
    while (rows.contains('\n')) {
        const std::size_t end = rows.find('\n');
        const std::string_view row = rows.substr(0, end);
        rows.remove_prefix(end + 1);
        if (!row.starts_with("test-scene,")) continue;
        ++count;
        const std::string_view span = row.substr(row.rfind(',') + 1);
        JAGE_CHECK(timed ? span.find_first_of("123456789") != std::string_view::npos : span.empty());
    }
    JAGE_CHECK(count == 3);
    JAGE_CHECK(run.stdout_text.contains("lod.mesh_threshold=1024.0:"));
    JAGE_CHECK(run.stdout_text.contains("frame GPU unavailable") == !timed);
}

// The content check: a closed room without a reflection probe is flagged, the same room with one and the open test scene are not.
JAGE_TEST(quality, the_matrix_flags_a_closed_room_without_a_reflection_probe) {
    if (!jage::test::require_native_backend("quality matrix")) return;
    const jage::test::TempDir out_tmp_1("quality-rooms", false);
    const std::string& out = out_tmp_1.path();
    const std::string_view args[] = {"quality", "matrix", "--out", out, "--scenes", "lamp-room,probe-room,test-scene", "--profiles", "desktop", "--keys", "aa.method", "--size", "320x180", "--frames", "0"};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    std::string text;
    json::Value checks;
    json::ParseError perr;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(out, "checks.json"), text) && json::parse(text, checks, perr));
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(out, "stills")));
    JAGE_CHECK(res.stdout_text.find("frame GPU unavailable") != std::string::npos);
    JAGE_CHECK(text.find("gpu_frame_ms_median") == std::string::npos);
    std::string table;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(out, "table.csv"), table));
    JAGE_CHECK(table.contains(",gpu_frame_ms_median\n") && table.ends_with(",\n"));
    std::size_t lamp = 99, probe = 99, open = 99;
    for (const json::Value& row : checks.find("rows")->as_array()) {
        const json::Value* rooms = row.find("probe_less_rooms");
        if (rooms == nullptr) continue;
        const std::string& scene = row.find("scene")->as_string();
        (scene == "lamp-room" ? lamp : scene == "probe-room" ? probe : open) = rooms->as_array().size();
    }
    std::printf("    lamp-room %zu, probe-room %zu, test-scene %zu cameras and lights in a closed room without a probe\n", lamp, probe, open);
    JAGE_CHECK(lamp == 17 && probe == 0 && open == 0);
    JAGE_CHECK(res.stdout_text.find("lamp-room desktop: 17 cameras and lights in a closed room without a reflection probe") != std::string::npos);
    (void)jage::platform::remove_directory(out);
}

namespace {
rn::QualityResolution tier_target(std::string_view tier) {
    rn::QualityRequest q;
    q.profile = "desktop";
    q.tier = tier;
    return rn::resolve_quality(q);
}
}  // namespace

JAGE_TEST(quality, only_the_hidden_frame_builds_inline_on_a_shared_device) {
    namespace r = jage::rhi;
    struct Probe final : rn::RendererFeature {
        std::string_view name() const noexcept override { return "hidden frame"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRendering; }
        void record(rn::FeatureFrame&) override {}
        void prepare(rn::Renderer& renderer, const rn::RenderSettings&) override {
            r::OffFrameBuild build;
            immediate = build.ready(renderer.device(), [] {});
            std::thread other([&] { beside = r::lazy_pipelines_off_frame(renderer.device()); });
            other.join();
        }
        bool immediate = false, beside = false;
    };
    auto dev = jage::test::try_create_native_device("shared quality");
    if (!jage::test::require_graphics_device(dev != nullptr, "quality rendering")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(0);
    {
        rn::Renderer renderer(*dev);
        auto other = std::make_unique<rn::Renderer>(*dev);
        jage::ecs::World world;
        rn::TestScene scene;
        std::string error;
        JAGE_CHECK(renderer.init(error) && other->init(error) && rn::build_test_scene(renderer, world, scene, error));
        renderer.set_threaded_pipelines(true, 0);
        other->set_threaded_pipelines(true, 0);
        other->set_threaded_pipelines(true, 0);
        rn::RenderSettings settings;
        settings.width = 160;
        settings.height = 90;
        auto probe = std::make_unique<Probe>();
        const Probe& seen = *probe;
        renderer.add_feature(std::move(probe));
        rn::QualityChange change;
        change.set_blocking(true);
        change.request(parsed(R"({"shadow_filter": 3})"));
        JAGE_CHECK(change.after_frame(renderer, world, settings, false, error) && change.frame_ended());
        std::printf("    hidden frame inline %d, other thread off frame %d\n", seen.immediate, seen.beside);
        JAGE_CHECK(seen.immediate && seen.beside && r::lazy_pipelines_off_frame(*dev));
        (void)change.frame_settings(settings);
        JAGE_CHECK(change.committed());
        other.reset();
        JAGE_CHECK(r::lazy_pipelines_off_frame(*dev));
    }
    JAGE_CHECK(!r::lazy_pipelines_off_frame(*dev));
    if (own_jobs) jage::jobs::stop();
}

// replays asked while one runs are parked, a change asked while loading waits, the last of three asks wins,
// the frames after the commit equal a fresh start's at the tier, and content streamed in before the commit draws.
JAGE_TEST(quality, a_tier_change_warms_before_it_commits_and_draws_a_fresh_start) {
    namespace r = jage::rhi;
    r::DeviceDesc dd;
    dd.name = "quality-change-test";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != r::Backend::Null, "quality rendering")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jage::jobs::started()) jage::jobs::stop(); } } jobs_stop{own_jobs};
    const json::Value empty(json::Object{});
    const json::Value low = rn::project_renderer_json(empty, nullptr, "desktop", {}, "low"), high = rn::project_renderer_json(empty, nullptr, "desktop", {}, "high");
    const auto start = [&](rn::Renderer& rnd, jage::ecs::World& w, rn::TestScene& ts, const json::Value& tier, rn::RenderSettings& s) {
        std::string error;
        std::vector<std::string> issues;
        JAGE_CHECK(rnd.init(error) && rn::build_test_scene(rnd, w, ts, error));
        (void)rn::apply_renderer_json(rnd, tier, {}, s, issues);
        s.width = 320;
        s.height = 180;
        s.environment_amortised = false;
    };
    std::string error;
    std::vector<std::uint8_t> fresh, image;
    // the fresh starts on the first device record the list the change replays
    r::record_pipelines(true);
    for (const json::Value* tier : {&low, &high}) {
        rn::Renderer fresh_rnd(*dev);
        jage::ecs::World fresh_world;
        rn::TestScene fresh_ts;
        rn::RenderSettings fresh_s;
        start(fresh_rnd, fresh_world, fresh_ts, *tier, fresh_s);
        for (int f = 0; f < 3; ++f) JAGE_CHECK(fresh_rnd.render_to_image(fresh_world, fresh_s, fresh, error));
    }
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    r::record_pipelines(false);

    rn::Renderer rnd(*dev);
    jage::ecs::World world;
    rn::TestScene ts;
    rn::RenderSettings s;
    start(rnd, world, ts, low, s);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    rn::QualityChange sw;
    sw.request(tier_target("high"), {}, list);
    JAGE_CHECK(sw.after_frame(rnd, world, s, true, error) && sw.pending());
    sw.request(tier_target("low"), {}, list);
    sw.request(tier_target("high"), {}, list);
    JAGE_CHECK(sw.stats().replaced == 2 && sw.stats().warms == 0);
    sw.set_blocking(true);
    JAGE_CHECK(sw.after_frame(rnd, world, s, true, error) && sw.stats().held_for_loading == 1 && sw.stats().warms == 0);
    s = sw.frame_settings(s);
    JAGE_CHECK(!sw.committed());
    JAGE_CHECK(sw.after_frame(rnd, world, s, false, error) && sw.stats().warms == 1 && sw.frame_ended());
    s = sw.frame_settings(s);
    for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    rn::RenderSettings want = s;
    std::vector<std::string> want_issues;
    rn::render_settings_from_json(high, want, want_issues);
    JAGE_CHECK(sw.committed() && s.msaa == want.msaa && s.shadow_filter == want.shadow_filter);
    JAGE_CHECK(image == fresh);
    // a chunk streams in between the hidden frame and the commit: it draws in the commit frame
    sw.request(tier_target("low"));
    JAGE_CHECK(sw.after_frame(rnd, world, s, false, error));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity streamed = world.create(types);
    world.get<jage::scene::Transform>(streamed)->position = {0, 3, 0};
    *world.get<rn::MeshRenderer>(streamed) = *world.get<rn::MeshRenderer>(ts.entities.front());
    const std::uint32_t visible_before = rnd.stats().visible;
    s = sw.frame_settings(s);
    JAGE_CHECK(sw.committed() && rnd.render_to_image(world, s, image, error) && rnd.stats().visible == visible_before + 1);
    // Close after the hidden frame while its private graph and target are still held.
    sw.request(tier_target("high"));
    JAGE_CHECK(sw.after_frame(rnd, world, s, false, error) && sw.frame_ended());
    const auto deferred = dev->frame_stats().deferred_destroys;
    sw.release();
    JAGE_CHECK(dev->frame_stats().deferred_destroys > deferred);
    JAGE_CHECK(rnd.render_to_image(world, s, image, error) && dev->lost_reason().empty());
}

// Bug: the replay job of a live change ran without rhi::UncountedCompiles, so every listed shader and pipeline it made counted as built in play.
JAGE_TEST(quality, the_replay_of_a_live_change_counts_nothing_as_built_in_play) {
    namespace r = jage::rhi;
    r::DeviceDesc dd;
    dd.name = "quality-replay-count-test";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != r::Backend::Null, "quality rendering")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jage::jobs::started()) jage::jobs::stop(); } } jobs_stop{own_jobs};
    const json::Value empty(json::Object{});
    const json::Value low = rn::project_renderer_json(empty, nullptr, "desktop", {}, "low"), high = rn::project_renderer_json(empty, nullptr, "desktop", {}, "high");
    const auto start = [&](rn::Renderer& rnd, jage::ecs::World& w, rn::TestScene& ts, const json::Value& tier, rn::RenderSettings& s) {
        std::string error;
        std::vector<std::string> issues;
        JAGE_CHECK(rnd.init(error) && rn::build_test_scene(rnd, w, ts, error));
        (void)rn::apply_renderer_json(rnd, tier, {}, s, issues);
        s.width = 320;
        s.height = 180;
        s.environment_amortised = false;
    };
    std::string error;
    std::vector<std::uint8_t> image;
    // the list of a build: every pipeline a start at either tier drew
    r::record_pipelines(true);
    for (const json::Value* tier : {&low, &high}) {
        rn::Renderer listed_rnd(*dev);
        jage::ecs::World listed_world;
        rn::TestScene listed_ts;
        rn::RenderSettings listed_s;
        start(listed_rnd, listed_world, listed_ts, *tier, listed_s);
        for (int f = 0; f < 3; ++f) JAGE_CHECK(listed_rnd.render_to_image(listed_world, listed_s, image, error));
    }
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    r::record_pipelines(false);

    rn::Renderer rnd(*dev);
    jage::ecs::World world;
    rn::TestScene ts;
    rn::RenderSettings s;
    start(rnd, world, ts, low, s);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    rn::QualityChange sw;
    sw.set_blocking(true);
    const std::uint64_t objects_before = r::compiled_objects();
    const r::CompileStats before = r::compile_stats();
    const std::size_t kept_before = dev->kept_ahead();
    sw.request(tier_target("high"), {}, list);
    // the frame that starts the replay waits for it, and the load holds the hidden frame back: only the job has run
    JAGE_CHECK(sw.after_frame(rnd, world, s, true, error) && sw.pending() && sw.stats().held_for_loading == 1 && sw.stats().warms == 0);
    const r::CompileStats replayed = r::compile_stats();
    const std::uint64_t job_objects = r::compiled_objects() - objects_before, job_pipelines = replayed.pipelines - before.pipelines;
    const std::uint64_t job_shaders = replayed.shaders_from_source + replayed.shaders_from_library - before.shaders_from_source - before.shaders_from_library;
    const std::size_t kept = dev->kept_ahead() - kept_before;
    std::printf("    %zu listed pipelines, the job dealt with %llu and %zu wait ahead; counted as built in play: %llu objects (%llu shaders, %llu pipelines)\n", r::pipeline_list_size(list),
                static_cast<unsigned long long>(sw.stats().replayed), kept, static_cast<unsigned long long>(job_objects), static_cast<unsigned long long>(job_shaders),
                static_cast<unsigned long long>(job_pipelines));
    JAGE_CHECK(r::pipeline_list_size(list) > 0 && sw.stats().replayed > 0 && kept > 0);
    JAGE_CHECK(job_objects == 0 && job_shaders == 0 && job_pipelines == 0);
    // the change goes through: the hidden frame and the frames after the commit take what the job made
    JAGE_CHECK(sw.after_frame(rnd, world, s, false, error) && sw.stats().warms == 1);
    s = sw.frame_settings(s);
    JAGE_CHECK(sw.committed());
    for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    std::printf("    the hidden frame made %llu objects itself, the whole change %llu; %zu still wait ahead\n", static_cast<unsigned long long>(sw.stats().warm_objects),
                static_cast<unsigned long long>(r::compiled_objects() - objects_before), dev->kept_ahead());
    sw.release();
}

// Bug: the list of a change beside play was an ordinary job in the line of the frame's thread, so a frame that waited for its own jobs made it.
JAGE_TEST(quality, a_frame_that_waits_for_its_own_jobs_makes_no_pipeline_of_a_change_beside_play) {
    namespace r = jage::rhi;
    namespace jobs = jage::jobs;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("quality-replay-thread-test");
    if (!jage::test::require_graphics_device(dev, "quality rendering")) return;
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    if (jobs::worker_count() < 2) { std::printf("    one worker: nothing runs beside a frame\n"); return; }
    std::string error;
    std::vector<std::uint8_t> image;
    rn::Renderer rnd(*dev);
    jage::ecs::World world;
    rn::TestScene ts;
    rn::RenderSettings s;
    JAGE_CHECK(rnd.init(error) && rn::build_test_scene(rnd, world, ts, error));
    s.width = s.height = 64;
    r::record_pipelines(true);
    JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    r::record_pipelines(false);
    JAGE_CHECK(r::pipeline_list_size(list) > 0);
    // every other thread of the pool is busy with a job of the frame
    std::atomic<bool> open{false};
    std::atomic<unsigned> busy{0};
    jobs::Counter frame;
    const unsigned others = jobs::worker_count() - 1;
    for (unsigned i = 0; i < others; ++i)
        jobs::run({.name = "test.frame-work", .subsystem = "test", .fn = [&] { busy.fetch_add(1); while (!open.load()) jage::platform::sleep_ns(1'000'000); }, .signal = &frame});
    for (const jage::test::HangDeadline wait(60); busy.load() < others && wait.open();) jage::platform::sleep_ns(1'000'000);
    rn::QualityChange sw;
    sw.request(tier_target("high"), {}, list, true);
    JAGE_CHECK(busy.load() == others && sw.after_frame(rnd, world, s, false, error) && sw.replays());
    std::thread ends([&] { jage::platform::sleep_ns(200'000'000); open = true; });
    jage::core::reset();
    { JAGE_PROFILE_ZONE("test.frame-wait", "test"); jobs::wait(frame); }
    const auto shot = jage::core::capture();
    ends.join();
    std::size_t waits = 0, taken = 0;
    for (const auto& t : shot.zones) if (t.name == "test.frame-wait") {
        ++waits;
        for (const auto& z : shot.zones) taken += z.thread == t.thread && z.name == "quality-change-replay" && z.start >= t.start && z.start <= t.end ? 1u : 0u;
    }
    std::printf("    %u threads busy; the frame's wait took %zu jobs of the change\n", others, taken);
    JAGE_CHECK(waits == 1 && taken == 0);
    sw.release();
}

// a key a running game cannot switch (bake, restart, none) says why; no key waits for a restart without one.
JAGE_TEST(quality, every_key_a_running_game_cannot_change_says_why) {
    std::size_t counts[7] = {};
    for (const rn::RenderFeatureKey& k : rn::render_feature_keys()) {
        ++counts[static_cast<std::size_t>(k.apply)];
        if (k.apply == rn::ApplyClass::Bake || k.apply == rn::ApplyClass::Start || k.apply == rn::ApplyClass::Restart || k.apply == rn::ApplyClass::None) {
            if (k.apply_note.empty()) std::printf("    %s: %s without a reason\n", std::string(k.key).c_str(), std::string(rn::apply_class_name(k.apply)).c_str());
            JAGE_CHECK(!k.apply_note.empty());
        }
    }
    std::printf("    frame %zu, variant %zu, resource %zu, bake %zu, start %zu, restart %zu, none %zu (the renderer's keys)\n", counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6]);
    JAGE_CHECK(counts[static_cast<std::size_t>(rn::ApplyClass::Start)] == 0 && counts[static_cast<std::size_t>(rn::ApplyClass::Restart)] == 1);
}

// One resolution order (manual 15, "Resolution order"): tier preset, project, project tier, profile, profile tier, game, unlocked player, command line, capability.
JAGE_TEST(quality, the_layers_resolve_in_one_order_from_the_tier_preset_to_the_capability_gate) {
    const json::Value project = parsed(R"({ "renderer": { "max_lights_per_cluster": 16, "shadow_filter": 2 }, "quality": { "tiers": { "low": { "max_lights_per_cluster": 12 } } } })");
    const json::Value profile = parsed(R"({ "renderer": { "shadow_filter": 3, "shadow_levels": 3, "reflection_probe_max_resolution": 128 }, "quality": { "keys": { "low": { "shadow_levels": 4, "max_reflection_probes": 6 } } } })");
    const json::Value game = parsed(R"({ "shadows.levels": 2, "shadows.filter": 1, "aa.msaa": 2, "shadows.atlas": 4096 })");
    const json::Value player = parsed(R"({ "shadows.filter": 0, "shadows.levels": 3, "aa.msaa": 8 })");
    const json::Value command = parsed(R"({ "aa.msaa": 4 })");
    const std::string locked[] = {"shadows.levels"};
    jage::rhi::Capabilities caps;
    caps.sample_counts = 0x5u;
    caps.max_texture_size = 2048;
    rn::QualityRequest q;
    q.project_settings = &project; q.profile_settings = &profile; q.profile = "desktop"; q.tier = "low";
    q.game_keys = &game; q.player_keys = &player; q.command_keys = &command; q.locked_keys = locked; q.capabilities = &caps;
    const rn::QualityResolution r = rn::resolve_quality(q);
    for (const std::string& i : r.issues) std::printf("    %s\n", i.c_str());
    const auto source = [&](std::string_view setting) { return rn::renderer_key_source(r, setting); };
    // the tier preset under the project, the project's tier block over its base keys, the profile over both
    JAGE_CHECK(r.tier == "low" && r.settings.impostor_frames == 8 && source("impostor_frames") == rn::QualitySource::Tier);
    JAGE_CHECK(r.settings.max_lights_per_cluster == 12 && source("max_lights_per_cluster") == rn::QualitySource::ProjectTier);
    JAGE_CHECK(r.settings.reflection_probe_max_resolution == 128 && source("reflection_probe_max_resolution") == rn::QualitySource::Profile);
    JAGE_CHECK(r.settings.max_reflection_probes == 6 && source("max_reflection_probes") == rn::QualitySource::ProfileTier);
    // game code over the profile tier; a locked key keeps the game's value against the player's file; the unlocked player's choice wins
    JAGE_CHECK(r.settings.shadow_levels == 2 && source("shadow_levels") == rn::QualitySource::Game);
    JAGE_CHECK(r.settings.shadow_filter == 0 && source("shadow_filter") == rn::QualitySource::Player);
    // the command line over the player (4 over 8, which the device could not take either), the capability gate over all
    JAGE_CHECK(r.settings.msaa == 4 && source("msaa") == rn::QualitySource::CommandLine);
    JAGE_CHECK(r.settings.shadow_atlas == 2048 && source("shadow_atlas") == rn::QualitySource::Capability);
    // a run-time tier change keeps the layers over the new tier and adds its keys to the command line
    rn::QualitySettings settings;
    settings.configure(q, {}, {});
    const json::Value change = parsed(R"({ "shadows.filter": 3 })");
    const rn::QualityResolution high = settings.resolve_change("high", change);
    JAGE_CHECK(high.tier == "high" && high.settings.impostor_frames != 8 && high.settings.shadow_levels == 2 && high.settings.shadow_filter == 3 &&
               rn::renderer_key_source(high, "shadow_filter") == rn::QualitySource::CommandLine);
    // a game's frame key set while the change warms is not in its target: it stays requested and applies at the next boundary
    JAGE_CHECK(settings.set("lod.bias", "0.5", rn::QualitySource::Game) && settings.frame_boundary());
    JAGE_CHECK(settings.set("lod.bias", "0.25", rn::QualitySource::Game));
    settings.commit_change("high", change, high);
    JAGE_CHECK(settings.active().tier == "high" && settings.active().settings.shadow_filter == 3 && settings.active().settings.shadow_levels == 2);
    JAGE_CHECK(settings.requested().settings.lod_bias == 0.25f && settings.active().settings.lod_bias != 0.25f && settings.frame_boundary() &&
               settings.active().settings.lod_bias == 0.25f);
    JAGE_CHECK(settings.set("shadows.filter", "1", rn::QualitySource::Game) && settings.requested().settings.shadow_filter == 3);
    // a --change-key value as --set takes it: a state name or a number in the key's range; the scale over the low preset's 0.75
    json::Value value;
    std::string why;
    JAGE_CHECK(rn::quality_value("render.scale_filter", "bilinear", value, why) && value.as_string() == "bilinear");
    JAGE_CHECK(!rn::quality_value("render.scale_filter", "trilinear", value, why) && !rn::quality_value("render.scale", "0.4", value, why));
    JAGE_CHECK(r.settings.render_scale == 0.75f && source("render_scale") == rn::QualitySource::Tier);
    const rn::QualityResolution scaled = settings.resolve_change("low", parsed(R"({ "render.scale": 0.5 })"));
    JAGE_CHECK(scaled.settings.render_scale == 0.5f && rn::renderer_key_source(scaled, "render_scale") == rn::QualitySource::CommandLine);
}

// A device class's capabilities force the keys that name them to their off-state, each with the capabilities it lacks (manual 15, "Capability gates").
JAGE_TEST(quality, a_device_class_forces_the_keys_whose_capabilities_it_lacks_and_names_them) {
    const json::Value command = parsed(R"({ "culling.stage": "gpu", "culling.occlusion": "on", "draws.indirect": true, "sky.gpu_tables": true, "gi.scene_clipmap": "high" })");
    const auto resolve = [&](jage::rhi::DeviceClass cls) {
        // the capabilities jage quality report --device-class resolves with
        const jage::rhi::Capabilities caps = jage::rhi::full_class_capabilities(cls, nullptr);
        rn::QualityRequest q;
        q.family = "mobile"; q.tier = "low"; q.command_keys = &command; q.capabilities = &caps;
        return rn::resolve_quality(q);
    };
    const auto state = [](const rn::QualityResolution& r, std::string_view key) -> const rn::QualityState* {
        for (const rn::ResolvedFeature& f : r.features)
            if (f.key != nullptr && f.key->key == key) return &f.state;
        return nullptr;
    };
    const auto forced = [&](const rn::QualityResolution& r, std::string_view key, std::string_view off, std::string_view lacks) {
        const rn::QualityState* s = state(r, key);
        if (s != nullptr) std::printf("    %s = %s (%s)\n", std::string(key).c_str(), s->state.c_str(), s->reason.c_str());
        return s != nullptr && s->state == off && s->source == rn::QualitySource::Capability && s->reason.find("the device lacks " + std::string(lacks)) != std::string::npos;
    };
    const auto kept = [&](const rn::QualityResolution& r, std::string_view key, std::string_view value) {
        const rn::QualityState* s = state(r, key);
        const bool ok = s != nullptr && s->state == value && s->source == rn::QualitySource::CommandLine;
        if (!ok && s != nullptr) std::printf("    %s = %s (%s), not %s from the command line\n", std::string(key).c_str(), s->state.c_str(), s->reason.c_str(), std::string(value).c_str());
        return ok;
    };
    // the heap and Vulkan classes keep every request, including the scene clipmap
    const rn::QualityResolution heap = resolve(jage::rhi::DeviceClass::Heap);
    JAGE_CHECK(kept(heap, "culling.stage", "gpu") && kept(heap, "culling.occlusion", "on") && kept(heap, "draws.indirect", "true") &&
               kept(heap, "sky.gpu_tables", "true") && kept(heap, "gi.scene_clipmap", "high") && heap.settings.scene_clipmap == rn::SceneClipmapTier::High);
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Vk13Bounded, jage::rhi::DeviceClass::Vk11}) {
        const rn::QualityResolution vk = resolve(cls);
        JAGE_CHECK(kept(vk, "gi.scene_clipmap", "high") && vk.settings.scene_clipmap == rn::SceneClipmapTier::High);
    }
    // gl32 and gl31: texture slots leave no unit for the clipmap and there are no compute-written draw buffers or first instance; sky tables stay
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl32, jage::rhi::DeviceClass::Gl31}) {
        const rn::QualityResolution gl = resolve(cls);
        JAGE_CHECK(forced(gl, "culling.stage", "cpu", "compute_buffers") && forced(gl, "culling.occlusion", "off", "compute_buffers"));
        JAGE_CHECK(forced(gl, "draws.indirect", "false", "base_instance") && kept(gl, "sky.gpu_tables", "true"));
        JAGE_CHECK(forced(gl, "gi.scene_clipmap", "off", "bindless_tables") && gl.settings.scene_clipmap == rn::SceneClipmapTier::Off);
    }
    // default resolution on gl31 (as jage quality report --device-class gl31 runs) resolves gi.scene_clipmap to off with its reason
    {
        const jage::rhi::Capabilities caps = jage::rhi::full_class_capabilities(jage::rhi::DeviceClass::Gl31, nullptr);
        rn::QualityRequest q;
        q.capabilities = &caps;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(forced(r, "gi.scene_clipmap", "off", "bindless_tables") && r.settings.scene_clipmap == rn::SceneClipmapTier::Off);
    }
    // gl30 has no compute, no storage textures, no bindless tables and no indirect draws
    const rn::QualityResolution gl30 = resolve(jage::rhi::DeviceClass::Gl30);
    JAGE_CHECK(forced(gl30, "culling.stage", "cpu", "compute_buffers") && forced(gl30, "draws.indirect", "false", "indirect_draws") &&
               forced(gl30, "sky.gpu_tables", "false", "compute, storage_textures") &&
               forced(gl30, "gi.scene_clipmap", "off", "compute, storage_textures, bindless_tables"));
    JAGE_CHECK(gl30.settings.cull_stage == rn::CullStage::Cpu && !gl30.settings.indirect && !gl30.settings.sky_gpu_tables &&
               gl30.settings.scene_clipmap == rn::SceneClipmapTier::Off);
}

// The GL classes refuse occlusion, the GPU cull stage and the scene clipmap, each with a line naming key, state, class and cause; the Vulkan classes refuse none.
JAGE_TEST(quality, the_gl_classes_refuse_occlusion_the_gpu_stage_and_the_scene_clipmap_with_a_named_line) {
    const std::pair<std::string_view, std::string_view> keys[] = {{"culling.occlusion", "culling.occlusion off on this device ("}, {"culling.stage", "culling.stage cpu on this device ("},
                                                                  {"gi.scene_clipmap", "gi.scene_clipmap off on this device ("}};
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const jage::rhi::Capabilities caps = jage::rhi::full_class_capabilities(cls, nullptr);
        JAGE_CHECK(!rn::occlusion_capable(caps) && !rn::gpu_cull_capable(caps) && !rn::scene_clipmap_capable(caps));
        for (const auto& [key, head] : keys) {
            const std::string line = rn::feature_refusal(caps, key);
            std::printf("    %s\n", line.c_str());
            JAGE_CHECK(line.starts_with(head) && line.find(std::string(jage::rhi::device_class_name(cls)) + "): ") != std::string::npos);
        }
    }
    JAGE_CHECK(rn::feature_refusal(jage::rhi::full_class_capabilities(jage::rhi::DeviceClass::Gl31, nullptr), "gi.scene_clipmap").find("texture slots") != std::string::npos);
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Heap, jage::rhi::DeviceClass::Vk13Bounded, jage::rhi::DeviceClass::Vk11}) {
        const jage::rhi::Capabilities caps = jage::rhi::full_class_capabilities(cls, nullptr);
        JAGE_CHECK(rn::occlusion_capable(caps) && rn::gpu_cull_capable(caps) && rn::scene_clipmap_capable(caps));
        for (const auto& [key, head] : keys) JAGE_CHECK(rn::feature_refusal(caps, key).empty());
    }
    JAGE_CHECK(rn::feature_refusal(jage::rhi::full_class_capabilities(jage::rhi::DeviceClass::Gl31, nullptr), "draws.indirect").empty());
}

// The registry names shadows.cascades and shadows.cascade_border keep their value under shadows.levels and shadows.fade on every path, each with an issue.
JAGE_TEST(quality, the_former_shadow_key_names_keep_their_value_on_every_path_with_an_issue) {
    const auto has = [](const std::vector<std::string>& issues, std::string_view text) {
        return std::any_of(issues.begin(), issues.end(), [&](const std::string& i) { return i.find(text) != std::string::npos; });
    };
    const std::string renamed = "shadows.cascades is now shadows.levels and keeps its value under it (manual 15, \"Shadow levels\")";
    // a player's saved graphics.json: kept under the new name, and saved back under it
    const jage::test::TempDir tmp("quality-former-shadow-keys", false);
    JAGE_CHECK(jage::platform::create_directories(tmp.path()));
    const std::string path = jage::platform::join(tmp.path(), "graphics.json");
    JAGE_CHECK(jage::platform::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"shadows.cascades":2,"shadows.cascade_border":0.3}})"));
    rn::QualityRequest q;
    q.profile = "desktop";
    rn::QualitySettings settings;
    settings.configure(q, path, "test");
    JAGE_CHECK(settings.requested().settings.shadow_levels == 2 && settings.requested().settings.shadow_fade == 0.3f);
    JAGE_CHECK(rn::renderer_key_source(settings.requested(), "shadow_levels") == rn::QualitySource::Player);
    JAGE_CHECK(settings.set("aa.msaa", "2", rn::QualitySource::Player));
    std::string saved;
    JAGE_CHECK(jage::platform::read_text(path, saved));
    JAGE_CHECK(saved.find("\"shadows.levels\"") != std::string::npos && saved.find("\"shadows.fade\"") != std::string::npos && saved.find("cascade") == std::string::npos);
    // game code, and unset and lock by the former name
    JAGE_CHECK(settings.set("shadows.cascades", "3", rn::QualitySource::Game) && settings.requested().settings.shadow_levels == 2);
    JAGE_CHECK(settings.unset("shadows.cascades", rn::QualitySource::Player) && settings.requested().settings.shadow_levels == 3);
    JAGE_CHECK(rn::renderer_key_source(settings.requested(), "shadow_levels") == rn::QualitySource::Game);
    // lock, unset and get by the former name: each warns, and each acts on the new key
    struct Capture { std::vector<std::string> warnings; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "quality") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    const auto warned = [&](std::string_view text) { const bool w = has(cap.warnings, text); cap.warnings.clear(); return w; };
    rn::QualitySettings locking;
    locking.configure(q, {}, {});
    const float fade = locking.requested().settings.shadow_fade;
    JAGE_CHECK(locking.lock("shadows.cascade_border") && warned("quality: shadows.cascade_border is now shadows.fade and keeps its value under it"));
    JAGE_CHECK(locking.set("shadows.fade", "0.35", rn::QualitySource::Player) && locking.requested().settings.shadow_fade == fade);
    rn::QualitySettings unsetting;
    unsetting.configure(q, {}, {});
    const std::uint32_t levels = unsetting.requested().settings.shadow_levels;
    JAGE_CHECK(unsetting.set("shadows.levels", "2", rn::QualitySource::Game) && unsetting.requested().settings.shadow_levels == 2 && levels != 2);
    JAGE_CHECK(unsetting.unset("shadows.cascades", rn::QualitySource::Game) && warned("quality: " + renamed) && unsetting.requested().settings.shadow_levels == levels);
    rn::QualitySettings getting;
    getting.configure(q, {}, {});
    JAGE_CHECK(getting.set("shadows.levels", "3", rn::QualitySource::Game) && cap.warnings.empty());
    const rn::ResolvedFeature* got = getting.get("shadows.cascades");
    JAGE_CHECK(got != nullptr && got->key->key == "shadows.levels" && got->state.state == "3" && warned("quality: " + renamed));
    // a layer that holds both names keeps the new one, whatever their order
    for (const char* keys : {R"({"shadows.levels":3,"shadows.cascades":2})", R"({"shadows.cascades":2,"shadows.levels":3})"}) {
        JAGE_CHECK(jage::platform::write_text(path, std::string(R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":)") + keys + "}"));
        rn::QualitySettings both_file;
        both_file.configure(q, path, "test");
        JAGE_CHECK(both_file.requested().settings.shadow_levels == 3 && warned("graphics.json: quality: " + renamed));
        const json::Value layer = parsed(keys);
        rn::QualityRequest b;
        b.profile = "desktop";
        b.command_keys = &layer;
        const rn::QualityResolution both_layer = rn::resolve_quality(b);
        JAGE_CHECK(both_layer.settings.shadow_levels == 3 && has(both_layer.issues, "quality: " + renamed));
        const json::Value tiered = parsed((std::string(R"({ "quality": { "tiers": { "high": )") + keys + " } } }").c_str());
        b.command_keys = nullptr;
        b.project_settings = &tiered;
        b.tier = "high";
        const rn::QualityResolution both_tier = rn::resolve_quality(b);
        JAGE_CHECK(both_tier.settings.shadow_levels == 3 && has(both_tier.issues, "quality: tier high: " + renamed));
    }
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    // --set: the value is checked against the new key's states, and the command line layer keeps it
    json::Value value;
    std::string why;
    JAGE_CHECK(rn::quality_value("shadows.cascades", "4", value, why) && !rn::quality_value("shadows.cascades", "5", value, why));
    JAGE_CHECK(why == "quality: invalid state for shadows.cascades; expected 1|2|3|4");
    const json::Value command = parsed(R"({ "shadows.cascades": 1, "shadows.cascade_border": 0.25 })");
    rn::QualityRequest c;
    c.profile = "desktop";
    c.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(c);
    for (const std::string& i : r.issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(r.settings.shadow_levels == 1 && r.settings.shadow_fade == 0.25f && rn::renderer_key_source(r, "shadow_levels") == rn::QualitySource::CommandLine);
    JAGE_CHECK(has(r.issues, "quality: " + renamed) && has(r.issues, "quality: shadows.cascade_border is now shadows.fade"));
    JAGE_CHECK(r.keys.find("shadows.levels") != nullptr && r.keys.find("shadows.cascades") == nullptr);
    // the removed key is refused by name
    JAGE_CHECK(!rn::quality_value("shadows.first_cascade_doubled", "true", value, why) && why.rfind("quality: shadows.first_cascade_doubled is gone: every level asks for shadows.level_resolution", 0) == 0);
    // a project's tier blocks and a profile's keys: the registry name keeps its value, a former name goes through the tier floor as the new one
    const json::Value project = parsed(R"({ "quality": { "tiers": { "high": { "shadows.cascades": 3 }, "low": { "cascades": 1 }, "medium": { "shadows.cascades": 1 } } } })");
    const json::Value profile = parsed(R"({ "quality": { "keys": { "high": { "shadows.cascade_border": 0.4 } } } })");
    rn::QualityRequest t;
    t.project_settings = &project; t.profile_settings = &profile; t.profile = "desktop"; t.tier = "high";
    const rn::QualityResolution high = rn::resolve_quality(t);
    for (const std::string& i : high.issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(high.settings.shadow_levels == 3 && rn::renderer_key_source(high, "shadow_levels") == rn::QualitySource::ProjectTier);
    JAGE_CHECK(high.settings.shadow_fade == 0.4f && rn::renderer_key_source(high, "shadow_fade") == rn::QualitySource::ProfileTier);
    JAGE_CHECK(has(high.issues, "quality: tier high: " + renamed) && has(high.issues, "quality: the profile's keys of high: shadows.cascade_border is now shadows.fade"));
    JAGE_CHECK(has(high.issues, "quality: tier low key cascades = 1 is under the tier floor of shadows.levels (floor 2)"));
    JAGE_CHECK(has(high.issues, "quality: tier medium key shadows.cascades = 1 is under the tier floor of shadows.levels (floor 2)"));
    // a renderer block with both names: the engine's name wins
    std::vector<std::string> issues;
    rn::RenderSettings both;
    rn::render_settings_from_json(parsed(R"({ "cascades": 1, "shadow_levels": 3, "pcf": 0, "shadow_filter": 2 })"), both, issues);
    JAGE_CHECK(both.shadow_levels == 3 && both.shadow_filter == 2 && has(issues, "renderer: cascades is now shadow_levels, which the file also sets and which wins"));
}

JAGE_TEST(quality, report_settings_and_command_keys_name_the_winning_layer) {
    const jage::test::TempDir folder_tmp_2("quality-report-settings", false);
    const std::string& folder = folder_tmp_2.path();
    JAGE_CHECK(jage::platform::create_directories(folder));
    const std::string path = jage::platform::join(folder, "graphics.json");
    JAGE_CHECK(jage::platform::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"shadows.levels":2,"aa.msaa":1}})"));
    const std::string_view args[] = {"quality", "report", "--settings", path, "--set", "shadows.levels=3", "--json"};
    jage::platform::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result));
    const auto report = parsed(result.stdout_text.c_str());
    bool command = false, player = false;
    for (const auto& key : report.find("keys")->as_array()) {
        if (key.find("key")->as_string() == "shadows.levels") command = key.find("state")->as_string() == "3" && key.find("source")->as_string() == "command line";
        if (key.find("key")->as_string() == "aa.msaa") player = key.find("state")->as_string() == "1" && key.find("source")->as_string() == "player";
    }
    JAGE_CHECK(command && player);
    // the former shadow names in the file and in --set keep their value under the new ones
    JAGE_CHECK(jage::platform::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"shadows.cascades":2}})"));
    const std::string_view former[] = {"quality", "report", "--settings", path, "--set", "shadows.cascade_border=0.5", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, former, result));
    command = player = false;
    const json::Value former_report = parsed(result.stdout_text.c_str());
    if (const json::Value* keys = former_report.find("keys")) for (const auto& key : keys->as_array()) {
        if (key.find("key")->as_string() == "shadows.levels") player = key.find("state")->as_string() == "2" && key.find("source")->as_string() == "player";
        if (key.find("key")->as_string() == "shadows.fade") command = key.find("state")->as_string() == "0.5" && key.find("source")->as_string() == "command line";
    }
    JAGE_CHECK(command && player);
    // quality matrix --keys takes the former name with the issue, then checks the state against the new key
    const std::string matrix_out = jage::platform::join(folder, "matrix");
    const std::string_view matrix[] = {"quality", "matrix", "--out", matrix_out, "--scenes", "lamp-room", "--keys", "shadows.cascades=9"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, matrix, result, 2));
    JAGE_CHECK(result.stderr_text.find("quality matrix: quality: shadows.cascades is now shadows.levels and keeps its value under it") != std::string::npos);
    JAGE_CHECK(result.stderr_text.find("quality matrix: quality: invalid state for shadows.levels; expected 1|2|3|4") != std::string::npos);
    for (const char* command_name : {"play", "quality"}) {
        const std::string_view help[] = {command_name, "--help"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, help, result));
        JAGE_CHECK(result.stdout_text.find("[--set key=value]...") != std::string::npos);
    }
    const std::string_view missing[] = {"quality", "report", "--set"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, missing, result, 2));
    const std::string_view invalid[] = {"play", folder, "--set", "aa.msaa=3"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, invalid, result, 2));
    const std::string_view named[] = {"play", folder, "--quality", "high"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, named, result, 2));
    JAGE_CHECK(jage::platform::remove_directory(folder));
}

JAGE_TEST(quality, the_report_names_the_key_that_keeps_a_ground_with_depths_flat) {
    const jage::test::TempDir tmp("quality-flat-ground", false);
    const auto file = [&](const char* name, const char* text) { return jage::platform::write_text(jage::platform::join(tmp.path(), name), text); };
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(tmp.path(), "scenes/Main")) && jage::platform::create_directories(jage::platform::join(tmp.path(), "assets")));
    JAGE_CHECK(file("project.json", R"({"format":"jage-project","version":1,"name":"Ground","id":"0123456789abcdef0123456789abcdef",
        "documents":[{"name":"Main","kind":"scene","path":"scenes/Main","boot":true,"persistent":false}],"settings":{"streaming":{"client":{"terrain_layers":"assets/layers.json"}}}})"));
    const auto said = [&](const char* tier, const char* keys, bool deep) {
        JAGE_CHECK(file("assets/layers.json", deep ? R"({"layers":[{"depth":0.06},{"depth":0},{}]})" : R"({"layers":[{"depth":0},{}]})"));
        rn::QualityReportOptions o;
        o.project = tmp.path();
        o.tier = tier;
        o.keys = parsed(keys);
        rn::QualitySettings settings;
        std::vector<std::string> notes;
        std::string error, out;
        JAGE_CHECK(rn::configure_quality_report(o, settings, notes, error) == 0);
        for (const std::string& n : notes) out += n;
        return out;
    };
    const std::string flat = "assets/layers.json: layers with a depth: 1, and they lie flat: ", both = R"({"terrain.relief":false,"terrain.relief_detail":0})";
    JAGE_CHECK(said("low", "{}", true).empty() && said("high", R"({"terrain.mask_maps":false})", true).empty() && said("high", R"({"terrain.relief":false})", true).empty());
    JAGE_CHECK(said("high", both.c_str(), true) == flat + "terrain.relief is false and terrain.relief_detail is 0; one of them is enough" && said("high", both.c_str(), false).empty());
    JAGE_CHECK(said("high", R"({"terrain.layers":false})", true) == flat + "terrain.layers is false" && said("high", R"({"terrain.lod":false})", true) == flat + "terrain.lod is false");
    JAGE_CHECK(said("low", R"({"shaders.profile":"low"})", true) == flat + "the mobile shaders (shaders.profile) draw no relief");
}

JAGE_TEST(quality, the_report_options_refuse_as_the_cli_and_the_settings_name_their_refusal) {
    const auto refusal = [](rn::QualityReportOptions o, int code, std::string_view text) {
        rn::QualitySettings settings;
        std::vector<std::string> notes;
        std::string error;
        return rn::configure_quality_report(o, settings, notes, error) == code && error == text;
    };
    rn::QualityReportOptions o;
    o.tier = "auto";
    JAGE_CHECK(refusal(o, 2, "quality report: --tier takes a quality tier: low, deck, medium, high or one of the project's"));
    o = {};
    o.device_class = "gl99";
    JAGE_CHECK(refusal(o, 2, "quality report: --device-class takes vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30"));
    o = {};
    o.keys.set("render.scale", json::Value(0.4));
    JAGE_CHECK(refusal(o, 2, "quality: invalid state for render.scale; expected 0.5..1"));
    o = {};
    o.project = JAGE_SOURCE_ROOT "/no/such/project";
    rn::QualitySettings unopened;
    std::vector<std::string> notes;
    std::string error;
    JAGE_CHECK(rn::configure_quality_report(o, unopened, notes, error) == 1 && error.rfind("quality report: ", 0) == 0);
    o = {};
    o.project = JAGE_SOURCE_ROOT "/tests/testgame/project";
    o.profile = "low";
    o.tier = "medium";
    o.keys.set("shadows.levels", json::Value(3));
    rn::QualitySettings settings;
    JAGE_CHECK(rn::configure_quality_report(o, settings, notes, error) == 0);
    JAGE_CHECK(settings.requested().tier == "medium" && settings.get("shadows.levels")->state.source == rn::QualitySource::CommandLine);
    JAGE_CHECK(notes.size() == 1 && notes[0].find("no profile low") != std::string::npos);
    JAGE_CHECK(!settings.set("render.scale", "0.4") && settings.refusal() == "quality: invalid state for render.scale; expected 0.5..1");
    JAGE_CHECK(!settings.lock("no.such") && settings.refusal() == "quality: cannot lock no.such");
    JAGE_CHECK(!settings.set_tier("ultra") && settings.refusal().rfind("quality: unknown tier 'ultra', this profile offers: ", 0) == 0);
    JAGE_CHECK(!settings.save() && settings.refusal() == "graphics.json: no file to save the player's keys to");
    // a player key whose file cannot be written: set and unset answer false, the key holds in memory
    const jage::test::TempDir tmp("quality-unwritable-settings", false);
    JAGE_CHECK(jage::platform::create_directories(tmp.path()));
    const std::string blocker = jage::platform::join(tmp.path(), "blocker");
    JAGE_CHECK(jage::platform::write_text(blocker, "a file where the folder would be"));
    const std::string unwritable = jage::platform::join(blocker, "graphics.json");
    o = {};
    o.settings_file = unwritable;
    rn::QualitySettings player;
    JAGE_CHECK(rn::configure_quality_report(o, player, notes, error) == 0);
    JAGE_CHECK(!player.set("aa.msaa", "2", rn::QualitySource::Player) && player.refusal() == "graphics.json: could not write " + unwritable);
    JAGE_CHECK(player.get("aa.msaa")->state.state == "2" && player.get("aa.msaa")->state.source == rn::QualitySource::Player);
    JAGE_CHECK(!player.unset("aa.msaa", rn::QualitySource::Player) && player.get("aa.msaa")->state.source != rn::QualitySource::Player);
    JAGE_CHECK(player.set("aa.msaa", "4", rn::QualitySource::Game));
}

JAGE_TEST(quality, feature_overrides_preserve_inherited_settings_and_do_not_enable_a_missing_feature) {
    const auto project = parsed(R"({"renderer":{"features":[{"type":"Decal","settings":{"technique":"DBuffer","max_draw_distance":73}}]}})");
    const auto disabled = parsed(R"({"decals.enabled":"absent","decals.technique":"ScreenSpace"})");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.player_keys = &disabled;
    const auto off = rn::resolve_quality(q);
    JAGE_CHECK(off.renderer.find("features")->as_array().empty());
    const auto enabled = parsed(R"({"decals.enabled":"present"})");
    q.command_keys = &enabled;
    const auto on = rn::resolve_quality(q);
    const auto& list = on.renderer.find("features")->as_array();
    JAGE_CHECK(list.size() == 1);
    JAGE_CHECK(list[0].find("settings")->find("max_draw_distance")->as_int() == 73);
    JAGE_CHECK(list[0].find("settings")->find("technique")->as_string() == "ScreenSpace");
    rn::QualitySettings settings;
    settings.configure({}, {}, {});
    JAGE_CHECK(settings.set("decals.technique", "ScreenSpace") && settings.frame_boundary());
    JAGE_CHECK(settings.active().renderer.find("features") == nullptr);
    JAGE_CHECK(!settings.get("decals.technique")->restart_required && settings.live_change_needed());
}

// Old project files that set the removed local_shadows (fold, low, full): a renderer block and a project tier block map it onto the local
// shadow keys with a note naming them; a profile's keys block, the command line and game keys refuse it naming them.
JAGE_TEST(quality, the_removed_local_shadows_key_maps_onto_the_local_shadow_keys_or_is_refused_naming_them) {
    const auto names_new = [](const std::string& text) { return text.find("local_shadow_atlas") != std::string::npos && text.find("local_shadow_resolution") != std::string::npos; };
    // the renderer block (project.json or a profile's renderer)
    for (const char* state : {"fold", "low", "full"}) {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(parsed((std::string(R"({"local_shadows": ")") + state + "\"}").c_str()), s, issues);
        for (const std::string& i : issues) std::printf("    renderer %s: %s\n", state, i.c_str());
        JAGE_CHECK(issues.size() == 1 && names_new(issues.front()));
        const rn::RenderSettings defaults;
        if (std::string_view(state) == "fold") JAGE_CHECK(s.local_shadow_atlas == 0 && s.local_shadow_resolution == defaults.local_shadow_resolution);
        if (std::string_view(state) == "low") JAGE_CHECK(s.local_shadow_atlas == 1024 && s.local_shadow_resolution == 256);
        if (std::string_view(state) == "full") JAGE_CHECK(s.local_shadow_atlas == defaults.local_shadow_atlas && s.local_shadow_resolution == defaults.local_shadow_resolution && issues.front().find("drop local_shadows") != std::string::npos);
    }
    // a project tier block: low and full map and build, with a note naming the new keys; fold stays under the floor as it was
    const json::Value project = parsed(R"({ "quality": { "tiers": { "high": { "shadows.local": "low" }, "medium": { "shadows.local": "full" } } } })");
    const std::vector<std::string> issues = rn::quality_issues(project, nullptr);
    for (const std::string& i : issues) std::printf("    tier: %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    const std::vector<std::string> notes = rn::quality_notes(project);
    for (const std::string& n : notes) std::printf("    note: %s\n", n.c_str());
    JAGE_CHECK(notes.size() == 2 && names_new(notes[0]) && names_new(notes[1]));
    rn::RenderSettings high, medium;
    std::vector<std::string> ignored;
    rn::render_settings_from_json(rn::project_renderer_json(project, nullptr, "desktop", {}, "high"), high, ignored);
    rn::render_settings_from_json(rn::project_renderer_json(project, nullptr, "desktop", {}, "medium"), medium, ignored);
    JAGE_CHECK(high.local_shadow_resolution == 256 && high.local_shadow_atlas == 1024 && medium.local_shadow_resolution == 512 && medium.local_shadow_atlas == 2048);
    const std::vector<std::string> fold = rn::quality_issues(parsed(R"({ "quality": { "tiers": { "low": { "shadows.local": "fold" } } } })"), nullptr);
    for (const std::string& i : fold) std::printf("    tier fold: %s\n", i.c_str());
    JAGE_CHECK(fold.size() == 1 && fold.front().find("local_shadow_atlas") != std::string::npos && fold.front().find("floor") != std::string::npos);
    // a profile's keys block refuses it
    const json::Value profile = parsed(R"({ "quality": { "keys": { "high": { "shadows.local": "low" } } } })");
    const std::vector<std::string> refused = rn::quality_issues(parsed("{}"), &profile);
    for (const std::string& i : refused) std::printf("    profile keys: %s\n", i.c_str());
    JAGE_CHECK(refused.size() == 1 && names_new(refused.front()));
    // the command line, game and player keys refuse it
    json::Value value;
    std::string error;
    JAGE_CHECK(!rn::quality_value("shadows.local", "low", value, error) && error.find("shadows.local_resolution") != std::string::npos && error.find("shadows.local_atlas") != std::string::npos);
    std::printf("    command line: %s\n", error.c_str());
}

// An old local_shadows in a renderer block is read in that block's own layer, before the block's other keys: a higher layer's new key wins,
// the same block's new key wins, and the report names the layer the value came from.
JAGE_TEST(quality, an_old_local_shadows_in_a_renderer_block_maps_in_its_own_layer) {
    const auto resolve = [](const json::Value& project, const json::Value* profile, const char* tier) {
        rn::QualityRequest q;
        q.project_settings = &project;
        q.profile_settings = profile;
        q.profile = "desktop";
        q.tier = tier;
        return rn::resolve_quality(q);
    };
    const auto settings_of = [](const json::Value& project, const json::Value* profile, const char* tier) {
        rn::RenderSettings s;
        std::vector<std::string> ignored;
        rn::render_settings_from_json(rn::project_renderer_json(project, profile, "desktop", {}, tier), s, ignored);
        return s;
    };
    // project.json fold under a profile's local_shadow_atlas 2048 at low: 2048 from the profile
    const json::Value fold = parsed(R"({ "renderer": { "local_shadows": "fold" } })");
    const json::Value profile = parsed(R"({ "renderer": { "local_shadow_atlas": 2048 } })");
    JAGE_CHECK(settings_of(fold, &profile, "low").local_shadow_atlas == 2048);
    const rn::QualityResolution under = resolve(fold, &profile, "low");
    std::printf("    fold under the profile's 2048: %s from source %d\n", feature(under, "shadows.local_atlas")->state.state.c_str(), static_cast<int>(feature(under, "shadows.local_atlas")->state.source));
    JAGE_CHECK(under.settings.local_shadow_atlas == 2048 && feature(under, "shadows.local_atlas")->state.state == "2048" && feature(under, "shadows.local_atlas")->state.source == rn::QualitySource::Profile);
    // alone it is the project's 0, and the tier's atlas is no default in force
    const rn::QualityResolution alone = resolve(fold, nullptr, "low");
    JAGE_CHECK(alone.settings.local_shadow_atlas == 0 && feature(alone, "shadows.local_atlas")->state.state == "0" && feature(alone, "shadows.local_atlas")->state.source == rn::QualitySource::Project);
    for (const auto& [k, v] : rn::tier_defaults_applied(fold, nullptr, "low")) JAGE_CHECK(k != "local_shadow_atlas");
    // project.json low under the project's medium tier block's shadows.local_resolution 512: 512 from the tier block, the atlas 1024 from project.json
    const json::Value low = parsed(R"({ "renderer": { "local_shadows": "low" }, "quality": { "tiers": { "medium": { "shadows.local_resolution": 512 } } } })");
    const rn::QualityResolution medium = resolve(low, nullptr, "medium");
    JAGE_CHECK(settings_of(low, nullptr, "medium").local_shadow_resolution == 512 && medium.settings.local_shadow_resolution == 512 && medium.settings.local_shadow_atlas == 1024);
    JAGE_CHECK(feature(medium, "shadows.local_resolution")->state.source == rn::QualitySource::ProjectTier && feature(medium, "shadows.local_atlas")->state.source == rn::QualitySource::Project);
    // within one block the new key wins whatever the members' order
    JAGE_CHECK(settings_of(parsed(R"({ "renderer": { "local_shadow_atlas": 2048, "local_shadows": "fold" } })"), nullptr, "high").local_shadow_atlas == 2048);
    JAGE_CHECK(settings_of(parsed(R"({ "renderer": { "local_shadows": "fold", "local_shadow_atlas": 2048 } })"), nullptr, "high").local_shadow_atlas == 2048);
    // each block's old key is a note naming its block (jage build lists the notes as warnings) and an issue of the quality report
    const std::vector<std::string> notes = rn::quality_notes(fold, &profile);
    const json::Value full = parsed(R"({ "renderer": { "local_shadows": "full" } })");
    const std::vector<std::string> profile_notes = rn::quality_notes(parsed("{}"), &full);
    for (const std::string& n : notes) std::printf("    note: %s\n", n.c_str());
    for (const std::string& n : profile_notes) std::printf("    note: %s\n", n.c_str());
    JAGE_CHECK(notes.size() == 1 && notes[0].find("project.json's local_shadows fold") != std::string::npos && notes[0].find("local_shadow_atlas 0") != std::string::npos);
    JAGE_CHECK(profile_notes.size() == 1 && profile_notes[0].find("the profile's local_shadows full") != std::string::npos && profile_notes[0].find("drop local_shadows") != std::string::npos);
    JAGE_CHECK(std::find(under.issues.begin(), under.issues.end(), notes[0]) != under.issues.end());
}

JAGE_TEST(quality, a_variant_lays_the_tier_over_the_defaults_and_keeps_the_scenes_own_keys) {
    rn::QualityScene scene;
    scene.name = "test-variant";
    scene.own_keys = "shadow_distance";
    scene.features = R"([{"type":"Decal","settings":{"technique":"DBuffer"}}])";
    const json::Value tier_json = rn::quality_preset("low");
    const json::Value variant = rn::quality_variant_json(scene, tier_json);
    JAGE_CHECK(variant.find("shadow_distance") == nullptr);
    const json::Value defaults = rn::render_settings_to_json(rn::RenderSettings{});
    for (const auto& [k, v] : defaults.as_object()) {
        if (k == "features" || k == "shadow_distance") continue;
        JAGE_CHECK(variant.find(k) != nullptr);
    }
    for (const auto& [k, v] : tier_json.as_object()) {
        const json::Value* got = variant.find(k);
        JAGE_CHECK(got != nullptr && json::write(*got) == json::write(v));
    }
    const json::Value* feats = variant.find("features");
    JAGE_CHECK(feats != nullptr && feats->type() == json::Type::Array && feats->as_array().size() == 1);
    if (feats != nullptr && feats->type() == json::Type::Array && !feats->as_array().empty())
        JAGE_CHECK(feats->as_array()[0].find("type")->as_string() == "Decal");

    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("quality-variant", false, "quality variant settings");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    JAGE_CHECK(rnd.init(error));
    rn::RenderSettings base;
    base.shadow_distance = 1234.0f;
    std::vector<std::string> issues;
    const rn::RenderSettings got = rn::quality_visit_settings(rnd, variant, {}, base, 640, 360, true, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(got.width == 640 && got.height == 360 && got.environment_amortised);
    JAGE_CHECK(got.shadow_distance == 1234.0f);
    rn::RenderSettings expected;
    std::vector<std::string> exp_issues;
    rn::render_settings_from_json(variant, expected, exp_issues);
    JAGE_CHECK(got.shadow_atlas == expected.shadow_atlas && got.shadow_levels == expected.shadow_levels && got.msaa == expected.msaa);
}

JAGE_TEST(quality, scene_clipmap_keeps_under_floor_off_and_resolves_without_warnings_on_non_gi_tiers) {
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("gi.scene_clipmap");
    JAGE_CHECK(key != nullptr && key->under_floor == "off");
    if (key == nullptr) return;
    JAGE_CHECK(rn::render_feature_state_under_floor(*key, "off"));
    JAGE_CHECK(!rn::render_feature_state_under_floor(*key, "low") && !rn::render_feature_state_under_floor(*key, "medium") &&
               !rn::render_feature_state_under_floor(*key, "high"));

    const json::Value empty = parsed("{}");
    const std::pair<const char*, rn::SceneClipmapTier> tiers[] = {
        {"low", rn::SceneClipmapTier::Low},
        {"medium", rn::SceneClipmapTier::Medium},
        {"high", rn::SceneClipmapTier::High},
    };
    for (const auto& [name, expected] : tiers) {
        rn::QualityRequest q;
        q.project_settings = &empty;
        q.tier = name;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty() && r.settings.scene_clipmap == expected && !r.settings.dynamic_gi);
        const json::Value report = rn::quality_report_json(r, q);
        JAGE_CHECK(report.find("warnings")->as_array().empty());
    }

    const json::Value bad_tier = parsed(R"({ "quality": { "tiers": { "low": { "gi.scene_clipmap": "off" } } } })");
    const std::vector<std::string> issues = rn::quality_issues(bad_tier, nullptr);
    JAGE_CHECK(issues.size() == 1 && issues[0].find("gi.scene_clipmap") != std::string::npos);
}

JAGE_TEST(quality, sky_and_local_shadow_reads_are_independent_and_opt_in) {
    const json::Value empty = parsed("{}");
    const json::Value both = parsed(R"({"gi.sky_visibility":true,"shadows.local_visibility":true})");
    for (const char* tier : {"low", "deck", "medium", "high"}) {
        rn::QualityRequest q;
        q.tier = tier;
        q.project_settings = &empty;
        const auto initial = rn::resolve_quality(q);
        JAGE_CHECK(initial.issues.empty() && !initial.settings.sky_visibility && !initial.settings.local_visibility);
        for (const char* key : {"gi.sky_visibility", "shadows.local_visibility"}) {
            const auto* f = feature(initial, key);
            JAGE_CHECK(f && f->state.state == "false" && f->key->apply == rn::ApplyClass::Variant);
        }
        q.game_keys = &both;
        const auto up = rn::resolve_quality(q);
        JAGE_CHECK(up.issues.empty() && up.settings.sky_visibility && up.settings.local_visibility);
        rn::RenderSettings copy;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::render_settings_to_json(up.settings), copy, issues);
        JAGE_CHECK(issues.empty() && copy.sky_visibility && copy.local_visibility);
        rn::render_settings_from_json(parsed(R"({"sky_visibility":false})"), copy, issues);
        JAGE_CHECK(issues.empty() && !copy.sky_visibility && copy.local_visibility);
        rn::render_settings_from_json(parsed(R"({"local_visibility":4})"), copy, issues);
        JAGE_CHECK(!issues.empty());
    }
}

// gi.bounce: off, vertex and pixel, off in every tier and profile; a project raises it per tier.
JAGE_TEST(quality, gi_bounce_is_off_in_every_preset_and_a_tier_block_sets_pixel) {
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("gi.bounce");
    JAGE_CHECK(key != nullptr && rn::find_render_feature_key("gi.indirect_model") == nullptr);
    if (key == nullptr) return;
    JAGE_CHECK(key->setting == "gi_bounce" && key->states == "off|vertex|pixel" && key->off == "off" && key->depends == "gi.scene_clipmap" && !rn::render_feature_key_gap(*key));
    const json::Value empty = parsed("{}");
    const json::Value raised = parsed(R"({ "quality": { "tiers": { "high": { "gi.bounce": "pixel" } } } })");
    for (const char* tier : {"low", "medium", "high"}) {
        rn::QualityRequest q;
        q.project_settings = &empty;
        q.tier = tier;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty() && r.settings.gi_bounce == rn::GiBounce::Off);
        q.project_settings = &raised;
        const rn::QualityResolution up = rn::resolve_quality(q);
        JAGE_CHECK(up.issues.empty() && (up.settings.gi_bounce == rn::GiBounce::Pixel) == (std::string_view(tier) == "high"));
    }
    for (const char* profile : {"low", "deck", "mobile", "desktop"}) {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_profile_defaults(profile), s, issues);
        JAGE_CHECK(issues.empty() && s.gi_bounce == rn::GiBounce::Off);
    }
    rn::RenderSettings s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(parsed(R"({ "gi_bounce": "pixel" })"), s, issues);
    JAGE_CHECK(issues.empty() && s.gi_bounce == rn::GiBounce::Pixel);
    JAGE_CHECK(rn::render_settings_to_json(s).find("gi_bounce")->as_string() == "pixel");
    rn::render_settings_from_json(parsed(R"({ "gi_bounce": "vertex" })"), s, issues);
    JAGE_CHECK(issues.empty() && rn::render_settings_to_json(s).find("gi_bounce")->as_string() == "vertex");
    rn::render_settings_from_json(parsed(R"({ "gi_bounce": "cell" })"), s, issues);
    JAGE_CHECK(issues.size() == 1 && issues[0].find("off, vertex or pixel") != std::string::npos);
    // a class whose textures bind to slots has no table for the gather's cells: the key is forced off and names it
    const json::Value pixel = parsed(R"({ "gi.bounce": "pixel" })");
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Heap, jage::rhi::DeviceClass::Gl31}) {
        const jage::rhi::Capabilities caps = jage::rhi::full_class_capabilities(cls, nullptr);
        rn::QualityRequest q;
        q.tier = "high"; q.command_keys = &pixel; q.capabilities = &caps;
        const rn::QualityResolution r = rn::resolve_quality(q);
        const bool heap = cls == jage::rhi::DeviceClass::Heap;
        JAGE_CHECK((r.settings.gi_bounce == rn::GiBounce::Pixel) == heap);
        bool named = false;
        for (const auto& [k, lacking] : r.lacking) named = named || (k == "gi.bounce" && lacking.find("bindless_tables") != std::string::npos);
        JAGE_CHECK(named != heap);
    }
}

JAGE_TEST(quality, terrain_sample_key_takes_off_colour_full_and_low_tier_defaults_to_colour) {
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("terrain.sample");
    JAGE_CHECK(key != nullptr);
    if (key == nullptr) return;
    JAGE_CHECK(key->setting == "terrain_sample" && key->states == "off|colour|full" && key->off == "off" && key->depends == "terrain.enabled");
    std::string why;
    JAGE_CHECK(rn::validate_quality_value("terrain.sample", json::Value("off"), why));
    JAGE_CHECK(rn::validate_quality_value("terrain.sample", json::Value("colour"), why));
    JAGE_CHECK(rn::validate_quality_value("terrain.sample", json::Value("full"), why));
    JAGE_CHECK(!rn::validate_quality_value("terrain.sample", json::Value("half"), why));
    const json::Value low_defaults = rn::renderer_profile_defaults("low");
    const json::Value* low_sample = low_defaults.find("terrain_sample");
    JAGE_CHECK(low_sample != nullptr && low_sample->type() == json::Type::String && low_sample->as_string() == "colour");
    const json::Value command = parsed(R"({ "terrain.sample": "off" })");
    rn::QualityRequest q;
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty() && r.settings.terrain_sample == rn::TerrainSample::Off &&
               rn::renderer_key_source(r, "terrain_sample") == rn::QualitySource::CommandLine);
    const json::Value empty = parsed("{}");
    rn::QualityRequest ql;
    ql.project_settings = &empty;
    ql.tier = "low";
    const rn::QualityResolution rl = rn::resolve_quality(ql);
    JAGE_CHECK(rl.issues.empty() && rl.settings.terrain_sample == rn::TerrainSample::Colour);
}

JAGE_TEST(quality, terrain_stochastic_defaults_off_on_low_and_deck_and_project_tiers_can_override_it) {
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("terrain.stochastic");
    JAGE_CHECK(key != nullptr);
    if (key == nullptr) return;
    JAGE_CHECK(key->setting == "terrain_stochastic" && key->states == "false|true" && key->off == "false" && key->depends == "terrain.layers" && !rn::render_feature_key_gap(*key));
    const json::Value empty = parsed("{}");
    for (const char* tier : {"low", "medium", "high"}) {
        rn::QualityRequest q;
        q.project_settings = &empty;
        q.tier = tier;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty() && r.settings.terrain_stochastic == (std::string_view(tier) != "low"));
    }
    for (const char* profile : {"low", "deck", "desktop"}) {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_profile_defaults(profile), s, issues);
        JAGE_CHECK(issues.empty() && s.terrain_stochastic == (std::string_view(profile) == "desktop"));
    }
    {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_family_defaults("mobile"), s, issues);
        JAGE_CHECK(issues.empty() && !s.terrain_stochastic);
    }
    const json::Value project = parsed(R"({ "quality": { "tiers": {
        "low": { "terrain.stochastic": true },
        "deck": { "base": "low", "terrain.stochastic": true }
    } } })");
    JAGE_CHECK(rn::quality_issues(project, nullptr).empty());
    for (const char* tier : {"low", "deck"}) {
        rn::QualityRequest q;
        q.project_settings = &project;
        q.tier = tier;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty() && r.settings.terrain_stochastic && !r.settings.terrain_normal_maps && !r.settings.terrain_mask_maps &&
                   rn::renderer_key_source(r, "terrain_stochastic") == rn::QualitySource::ProjectTier);
    }
}

JAGE_TEST(quality, range_keys_with_units_accept_overrides_from_every_layer) {
    json::Value parsed_value;
    std::string why;
    // Terrain distance keys and contact shadow keys carry trailing unit text ("metres") in their state descriptor.
    for (const char* text : {"8", "48", "48.0", "96.0", "65536"}) {
        JAGE_CHECK(rn::quality_value("terrain.lod_distance", text, parsed_value, why));
        JAGE_CHECK(why.empty());
    }
    for (const char* bad : {"7.9", "65537", "far"}) {
        JAGE_CHECK(!rn::quality_value("terrain.lod_distance", bad, parsed_value, why));
        JAGE_CHECK(why.find("invalid state descriptor") == std::string::npos);
    }
    for (const char* text : {"16", "600", "600.0", "1000000"}) {
        why.clear();
        JAGE_CHECK(rn::quality_value("terrain.colour_distance", text, parsed_value, why));
        JAGE_CHECK(why.empty());
    }
    for (const char* bad : {"15", "1000001", "far"}) {
        JAGE_CHECK(!rn::quality_value("terrain.colour_distance", bad, parsed_value, why));
        JAGE_CHECK(why.find("invalid state descriptor") == std::string::npos);
    }
    JAGE_CHECK(rn::quality_value("shadows.contact_length", "0.5", parsed_value, why));
    JAGE_CHECK(!rn::quality_value("shadows.contact_length", "3.0", parsed_value, why) && why.find("invalid state descriptor") == std::string::npos);
    JAGE_CHECK(rn::quality_value("shadows.contact_thickness", "0.05", parsed_value, why));
    JAGE_CHECK(!rn::quality_value("shadows.contact_thickness", "1.0", parsed_value, why) && why.find("invalid state descriptor") == std::string::npos);

    // Command line override over the high tier resolves cleanly without warnings and reports CommandLine.
    const json::Value command = parsed(R"({ "terrain.lod_distance": 48, "terrain.colour_distance": 600 })");
    rn::QualityRequest q;
    q.tier = "high";
    q.command_keys = &command;
    const rn::QualityResolution r = rn::resolve_quality(q);
    JAGE_CHECK(r.issues.empty());
    JAGE_CHECK(r.settings.terrain_lod_distance == 48.0f && r.settings.terrain_colour_distance == 600.0f);
    JAGE_CHECK(rn::renderer_key_source(r, "terrain_lod_distance") == rn::QualitySource::CommandLine);
    JAGE_CHECK(rn::renderer_key_source(r, "terrain_colour_distance") == rn::QualitySource::CommandLine);

    // Project tier, profile, game and player layers all accept the keys without descriptor errors.
    const json::Value project = parsed(R"({ "quality": { "tiers": { "high": { "terrain.lod_distance": 64, "terrain.colour_distance": 800 } } } })");
    JAGE_CHECK(rn::quality_issues(project, nullptr).empty());
    rn::QualityRequest qp;
    qp.project_settings = &project;
    qp.tier = "high";
    const rn::QualityResolution rp = rn::resolve_quality(qp);
    JAGE_CHECK(rp.issues.empty() && rp.settings.terrain_lod_distance == 64.0f && rp.settings.terrain_colour_distance == 800.0f &&
               rn::renderer_key_source(rp, "terrain_lod_distance") == rn::QualitySource::ProjectTier);

    rn::QualitySettings live;
    rn::QualityRequest ql;
    ql.tier = "high";
    live.configure(ql, "", "test");
    JAGE_CHECK(live.set("terrain.lod_distance", "48.0", rn::QualitySource::Game));
    JAGE_CHECK(live.set("terrain.colour_distance", "600.0", rn::QualitySource::Player));
    JAGE_CHECK(live.requested().issues.empty() && live.requested().settings.terrain_lod_distance == 48.0f &&
               live.requested().settings.terrain_colour_distance == 600.0f &&
               rn::renderer_key_source(live.requested(), "terrain_lod_distance") == rn::QualitySource::Game &&
               rn::renderer_key_source(live.requested(), "terrain_colour_distance") == rn::QualitySource::Player);

    // Every writable range key in the registry parses its own bounds without returning "invalid state descriptor".
    std::size_t range_keys = 0;
    for (const rn::RenderFeatureKey& k : rn::render_feature_keys()) {
        if (k.sw == rn::SwitchKind::None || k.states.find("..") == std::string_view::npos || k.states.find('|') != std::string_view::npos) continue;
        ++range_keys;
        std::string err;
        (void)rn::validate_quality_value(k.key, json::Value(0), err);
        JAGE_CHECK(err.find("invalid state descriptor") == std::string::npos);
    }
    JAGE_CHECK(range_keys >= 15);
}

JAGE_TEST(quality, set_tier_and_live_variant_or_resource_keys_leave_only_restart_and_bake_for_restart) {
    const json::Value project = parsed(R"({ "quality": { "tiers": { "ultra": { "base": "high" } } } })");
    const json::Value cmd = parsed(R"({ "shadows.levels": 2 })");
    rn::QualityRequest q;
    q.project_settings = &project;
    q.tier = "low";
    q.command_keys = &cmd;
    rn::QualitySettings settings;
    settings.configure(q, {}, {});
    const std::vector<std::string> offered = settings.tiers();
    JAGE_CHECK(offered.size() == 5 && offered[0] == "low" && offered[1] == "deck" && offered[2] == "medium" && offered[3] == "high" && offered[4] == "ultra");
    JAGE_CHECK(settings.active().tier == "low" && !settings.live_change_pending());
    // unknown tier returns false and emits a warning diagnostic
    std::vector<std::string> warnings;
    void* prev_user = nullptr;
    const auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.subsystem == "quality" && d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(u)->emplace_back(d.message);
    }, &warnings);
    JAGE_CHECK(!settings.set_tier("nonexistent"));
    jage::core::set_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(!warnings.empty() && warnings.front().find("unknown tier") != std::string::npos);
    JAGE_CHECK(!settings.live_change_pending() && settings.active().tier == "low");
    // game layer and command-line layer survive set_tier
    JAGE_CHECK(settings.set("shadows.filter", "1"));
    const std::uint64_t v0 = settings.live_request_version();
    JAGE_CHECK(settings.set_tier("high"));
    JAGE_CHECK(settings.live_change_needed() && settings.live_change_pending() && settings.live_request_version() == v0 + 1);
    JAGE_CHECK(settings.active().tier == "low" && settings.requested().tier == "high");
    JAGE_CHECK(settings.get("shadows.levels")->state.state == "2" && settings.get("shadows.filter")->state.state == "1");
    settings.set_live_in_flight(true);
    settings.commit_live_change(settings.requested());
    JAGE_CHECK(settings.active().tier == "high" && !settings.live_change_pending());
    JAGE_CHECK(settings.active().settings.shadow_levels == 2 && settings.active().settings.shadow_filter == 1);
    // variant and resource keys trigger a live change instead of restart_required
    const std::uint64_t v1 = settings.live_request_version();
    JAGE_CHECK(settings.set("render.scale", "0.5") && settings.set("aa.msaa", "1"));
    JAGE_CHECK(settings.live_change_needed() && settings.live_request_version() == v1 + 2);
    JAGE_CHECK(!settings.get("render.scale")->restart_required && settings.get("render.scale")->state.reason.find("pending live change") != std::string::npos);
    JAGE_CHECK(!settings.get("aa.msaa")->restart_required && settings.get("aa.msaa")->state.reason.find("pending live change") != std::string::npos);
    settings.commit_live_change(settings.requested());
    JAGE_CHECK(!settings.live_change_pending() && settings.active().settings.render_scale == 0.5f && settings.active().settings.msaa == 1);
    // restart and bake keys remain restart_required and do not queue a live change
    const std::uint64_t v2 = settings.live_request_version();
    JAGE_CHECK(settings.set("shaders.profile", "low") && settings.set("impostors.frames", "6"));
    JAGE_CHECK(settings.get("shaders.profile")->restart_required && settings.get("shaders.profile")->state.reason.find("applies at restart") != std::string::npos);
    JAGE_CHECK(settings.get("impostors.frames")->restart_required && settings.get("impostors.frames")->state.reason.find("applies at restart") != std::string::npos);
    JAGE_CHECK(!settings.live_change_needed() && settings.live_request_version() == v2);
    // reverting to the active tier while an in-flight change warms drops live_change_needed and bumps version
    JAGE_CHECK(settings.set_tier("low"));
    settings.set_live_in_flight(true);
    const std::uint64_t v3 = settings.live_request_version();
    JAGE_CHECK(settings.set_tier("high") && !settings.live_change_needed() && settings.live_change_pending() && settings.live_request_version() == v3 + 1);
    settings.set_live_in_flight(false);
    JAGE_CHECK(!settings.live_change_pending());
}

JAGE_TEST(quality, set_tier_during_in_flight_cli_change_survives_commit_and_cancelled_tier_skips_boundary) {
    const json::Value empty = parsed("{}");
    rn::QualityRequest q;
    q.project_settings = &empty;
    q.tier = "low";
    rn::QualitySettings settings;
    settings.configure(q, {}, {});
    const std::uint64_t g0 = settings.generation();
    JAGE_CHECK(settings.set_tier("high") && settings.live_change_needed());
    JAGE_CHECK(settings.set_tier("low") && !settings.live_change_needed());
    JAGE_CHECK(!settings.frame_boundary() && settings.generation() == g0);
    // Clearing a published restart-required key still publishes at the next frame boundary.
    JAGE_CHECK(settings.set("impostors.frames", "6") && settings.frame_boundary());
    const std::uint64_t g1 = settings.generation();
    JAGE_CHECK(settings.unset("impostors.frames") && settings.frame_boundary() && settings.generation() == g1 + 1);
    const rn::QualityResolution high_res = settings.resolve_change("high", empty);
    settings.set_live_in_flight(true);
    JAGE_CHECK(settings.set_tier("medium") && settings.live_change_pending());
    const std::uint64_t v_before = settings.live_request_version();
    settings.commit_change("high", empty, high_res);
    JAGE_CHECK(settings.active().tier == "high");
    JAGE_CHECK(settings.live_change_needed() && settings.live_change_pending() && settings.requested().tier == "medium");
    JAGE_CHECK(settings.live_request_version() > v_before);
    // Re-requesting the current tier while a CLI change is in flight also survives the CLI commit.
    settings.commit_live_change(settings.requested());
    JAGE_CHECK(settings.active().tier == "medium" && !settings.live_change_needed());
    settings.set_live_in_flight(true);
    JAGE_CHECK(settings.set_tier("medium"));
    const std::uint64_t v2 = settings.live_request_version();
    settings.commit_change("high", empty, high_res);
    JAGE_CHECK(settings.active().tier == "high" && settings.live_change_needed() && settings.requested().tier == "medium" && settings.live_request_version() > v2);
}

JAGE_TEST(quality, async_quality_change_replace_cancel_unstage_and_deferred_frame_keys) {
    namespace r = jage::rhi;
    r::DeviceDesc dd;
    dd.name = "quality-async-cancel-test";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != r::Backend::Null, "quality rendering")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jage::jobs::started()) jage::jobs::stop(); } } jobs_stop{own_jobs};
    const json::Value empty(json::Object{});
    const json::Value low = rn::project_renderer_json(empty, nullptr, "desktop", {}, "low");
    rn::Renderer rnd(*dev);
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    std::vector<std::string> issues;
    JAGE_CHECK(rnd.init(error) && rn::build_test_scene(rnd, world, ts, error));
    rn::RenderSettings s;
    (void)rn::apply_renderer_json(rnd, low, {}, s, issues);
    s.width = 160;
    s.height = 90;
    s.environment_amortised = false;
    s.texture_mip_limit = 1;
    rnd.textures().set_mip_limit(1);
    std::vector<jage::assets::Image> mips;
    for (std::uint32_t dim = 32; dim >= 4; dim /= 2) {
        jage::assets::Image img;
        img.width = dim;
        img.height = dim;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.assign(static_cast<std::size_t>(dim) * dim * 4u, 0x80u);
        mips.push_back(std::move(img));
    }
    JAGE_CHECK(rnd.textures().add_mips("cancel-mip-chain", mips) != 0);
    JAGE_CHECK(rnd.textures().mip_limit() == 1 && rnd.textures().mip_count("cancel-mip-chain") == 3 && rnd.textures().staged_mip_chains() == 0);
    std::vector<std::uint8_t> image;
    JAGE_CHECK(rnd.render_to_image(world, s, image, error));

    // Async path (blocking left false): stage, replace while pending, cancel and restore committed mip limit with no staged chain.
    rn::QualityChange sw;
    sw.request(tier_target("high"));
    JAGE_CHECK(sw.after_frame(rnd, world, s, true, error) && sw.pending());
    JAGE_CHECK(rnd.textures().mip_limit() == 0 && rnd.textures().staged_mip_chains() == 1 && sw.stats().commits == 0);
    sw.request(tier_target("medium"));
    JAGE_CHECK(sw.stats().replaced == 1 && sw.stats().commits == 0);
    JAGE_CHECK(sw.after_frame(rnd, world, s, true, error) && sw.pending());
    sw.cancel(&rnd);
    JAGE_CHECK(!sw.pending() && rnd.textures().mip_limit() == 1 && rnd.textures().staged_mip_chains() == 0 && rnd.textures().mip_count("cancel-mip-chain") == 3);
    JAGE_CHECK(sw.after_frame(rnd, world, s, false, error) && !sw.pending());
    s = sw.frame_settings(s);
    JAGE_CHECK(!sw.committed() && sw.stats().commits == 0 && s.texture_mip_limit == 1);

    // Frame-class keys deferred while a live async change is pending commit together with the variant key.
    rn::QualityRequest q;
    q.project_settings = &empty;
    q.tier = "low";
    rn::QualitySettings settings;
    settings.configure(q, {}, {});
    JAGE_CHECK(settings.set("aa.msaa", "1") && settings.set("lod.bias", "0.5"));
    JAGE_CHECK(settings.live_change_needed() && settings.active().settings.msaa != 1 && settings.active().settings.lod_bias == 0.0f);
    rn::QualityResolution target_res = settings.requested();
    settings.set_live_in_flight(true);
    sw.request(target_res);
    bool committed = false;
    for (int f = 0; f < 32 && !committed; ++f) {
        JAGE_CHECK(sw.after_frame(rnd, world, s, false, error));
        s = sw.frame_settings(s);
        committed = sw.committed();
    }
    JAGE_CHECK(committed && sw.stats().commits == 1 && s.msaa == 1 && s.lod_bias == 0.5f);
    settings.commit_live_change(target_res);
    JAGE_CHECK(!settings.live_change_pending() && settings.active().settings.msaa == 1 && settings.active().settings.lod_bias == 0.5f);
    JAGE_CHECK(rnd.render_to_image(world, s, image, error));
    sw.release();
}

JAGE_TEST(quality, quality_matrix_keys_refuses_states_the_quality_validator_refuses) {
    const jage::test::TempDir temp("quality-matrix-states");
    const std::string out = jage::platform::join(temp.path(), "out");
    jage::platform::ProcessResult r;
    const std::string_view march[] = {"quality", "matrix", "--out", out, "--scenes", "lamp-room", "--frames", "0", "--size", "320x180", "--keys", "weather.cloud_march_steps=5"};
    const bool march_refused = jage::test::run_process(JAGE_CLI_BINARY, march, r, 2);
    const bool march_wording = r.stderr_text.find("expected 0, or 8 to 128") != std::string::npos;
    std::printf("    cloud_march_steps=5: rc=%d wording=%d\n", r.exit_code, march_wording ? 1 : 0);
    JAGE_CHECK(march_refused && march_wording);
    const std::string_view frac[] = {"quality", "matrix", "--out", out, "--scenes", "lamp-room", "--frames", "0", "--size", "320x180", "--keys", "exposure.metering_stride=2.5"};
    const bool frac_refused = jage::test::run_process(JAGE_CLI_BINARY, frac, r, 2);
    const bool frac_wording = r.stderr_text.find("invalid state for exposure.metering_stride") != std::string::npos;
    std::printf("    exposure.metering_stride=2.5: rc=%d wording=%d\n", r.exit_code, frac_wording ? 1 : 0);
    JAGE_CHECK(frac_refused && frac_wording);
    const std::string_view hex[] = {"quality", "matrix", "--out", out, "--scenes", "lamp-room", "--frames", "0", "--size", "320x180", "--keys", "exposure.metering_stride=0x2"};
    const bool hex_refused = jage::test::run_process(JAGE_CLI_BINARY, hex, r, 2);
    const bool hex_wording = r.stderr_text.find("invalid state for exposure.metering_stride") != std::string::npos;
    std::printf("    exposure.metering_stride=0x2: rc=%d wording=%d\n", r.exit_code, hex_wording ? 1 : 0);
    JAGE_CHECK(hex_refused && hex_wording);
}
