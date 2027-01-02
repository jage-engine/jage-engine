// source: own, manual 15 "Quality"
#include "jage/renderer/renderer_settings.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <type_traits>

#include "jage/core/command.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/saturate.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/contact_shadows.hpp"
#include "jage/renderer/shadow_penumbra.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kUnknownKeyIssue = "renderer: unknown key ", kUnknownMemberIssue = "quality: unknown member ";

std::map<std::string, FeatureFactory, std::less<>>& registry() { static std::map<std::string, FeatureFactory, std::less<>> r; return r; }
std::mutex& registry_mutex() { static std::mutex m; return m; }
bool number(const Value& v) { return v.type() == core::json::Type::Int || v.type() == core::json::Type::Double; }
constexpr double kFloatMax = static_cast<double>(std::numeric_limits<float>::max());
constexpr float kLowTerrainLodDistance = 48.0f;
constexpr std::string_view kLevelEndsForm = "auto or one to three increasing positive inner ends in metres or shares below 1 (manual 15, \"Shadow levels\")";

Value level_ends_json(const ShadowLevelEnds& ends) {
    Array inner;
    for (double end : ends.inner) {
        if (end == 0) break;
        inner.emplace_back(end);
    }
    if (inner.empty()) return Value("auto");
    return Value(Object{{ends.shares ? "shares" : "metres", Value(std::move(inner))}});
}

// The removed local_shadows (fold, low, full) as the keys that replace it: fold no atlas, low the low tier's caps, full nothing.
bool legacy_local_shadows(const Value& v, Object& keys) {
    if (v.type() != core::json::Type::String) return false;
    const std::string& state = v.as_string();
    if (state == "fold") { keys.emplace_back("local_shadow_atlas", Value(static_cast<std::int64_t>(0))); return true; }
    if (state == "low") {
        const Value low = quality_preset("low");
        for (const char* k : {"local_shadow_resolution", "local_shadow_atlas"}) if (const Value* x = low.find(k)) keys.emplace_back(k, *x);
        return true;
    }
    return state == "full";
}
std::string legacy_local_shadows_text(const Object& keys) {
    std::string out;
    for (const auto& [k, v] : keys) { if (!out.empty()) out += " and "; out += k + " " + std::to_string(v.as_int()); }
    return out + (keys.size() == 1 ? std::string(" (local_shadow_resolution unchanged)") : std::string());
}
constexpr const char* kLocalShadowsKeys = "shadows.local_resolution (local_shadow_resolution) and shadows.local_atlas (local_shadow_atlas, 0 folds every spot and point light)";
// The issue of a mapped local_shadows: the keys to write, or for full that the key goes.
std::string legacy_local_shadows_issue(const std::string& state, const Object& keys) {
    if (keys.empty()) return "local_shadows " + state + " is the engine's default, the tier's local_shadow_resolution and local_shadow_atlas; drop local_shadows, it is no setting";
    return "local_shadows " + state + " is read as " + legacy_local_shadows_text(keys) + "; write those keys, local_shadows is no setting";
}
// A renderer block with a mapped local_shadows as its replacing keys first, so the block's own keys win: else the block itself.
Value renderer_block_keys(const Value& block) {
    const Value* old = block.type() == core::json::Type::Object ? block.find("local_shadows") : nullptr;
    Object o;
    if (old == nullptr || !legacy_local_shadows(*old, o)) return block;
    for (const auto& [k, v] : block.as_object()) if (k != "local_shadows") o.emplace_back(k, v);
    return Value(std::move(o));
}

// A renderer key's value of another JSON type than the setting's (0 for a bool, null for a number): the message, else empty.
std::string wrong_type(std::string_view setting, const Value& v, std::string_view shown = {}) {
    if (setting == "shadow_level_ends") {
        ShadowLevelEnds ends;
        if (parse_shadow_level_ends(v, ends)) return {};
        return std::string(shown.empty() ? setting : shown) + " takes " + std::string(kLevelEndsForm);
    }
    static const Value defaults = render_settings_to_json(RenderSettings{});
    const Value* d = defaults.find(setting);
    if (d == nullptr) return {};
    const bool same = number(*d) ? number(v) : d->type() == v.type();
    if (same) return {};
    const char* kind = number(*d) ? "a number" : d->type() == core::json::Type::Bool ? "true or false" : d->type() == core::json::Type::String ? "a string" : "a list";
    std::string text = core::json::write_line(v);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    return std::string(shown.empty() ? setting : shown) + " takes " + kind + ", not " + text;
}

std::unique_ptr<RendererFeature> make_fullscreen(const Value& d, std::string_view folder, std::string& error) {
    FullscreenFeatureDesc desc;
    if (const Value* v = d.find("name")) desc.name = v->as_string();
    const Value* shader = d.find("shader");
    if (shader == nullptr || shader->as_string().empty()) { error = "FullScreenPass needs a shader"; return nullptr; }
    const std::string base = folder.empty() ? std::string(".") : std::string(folder);  // a renderer file named by its bare name lies in the working folder
    desc.shader = platform::join(base, shader->as_string());
    // a project's shader lies below the project: the same answer whether a file outside exists
    if (!shaders::inside_shader_roots(desc.shader, {base})) { error = "FullScreenPass shader \"" + shader->as_string() + "\" is outside the project"; return nullptr; }
    if (const Value* v = d.find("entry")) desc.entry = v->as_string();
    if (const Value* v = d.find("event"); v != nullptr && !render_pass_event_from_name(v->as_string(), desc.event)) { error = "unknown event " + v->as_string(); return nullptr; }
    if (const Value* v = d.find("offset")) desc.offset = core::saturate_cast<int>(v->as_double());
    if (const Value* v = d.find("blend")) desc.blend = v->as_bool();
    if (const Value* v = d.find("reactive")) {
        if (!v->is_number() || !(v->as_double() >= 0.0 && v->as_double() <= 1.0)) { error = "FullScreenPass reactive takes 0 to 1"; return nullptr; }
        desc.reactive = static_cast<float>(v->as_double());
    }
    if (const Value* v = d.find("params")) { const Array& a = v->as_array(); for (std::size_t i = 0; i < a.size() && i < 32; ++i) desc.params[i] = static_cast<float>(a[i].as_double()); }
    return std::make_unique<FullscreenFeature>(std::move(desc));
}
const FeatureRegistration kFullscreen{"FullScreenPass", &make_fullscreen};
}  // namespace

void append_triangle_stats(Object& o, const RenderStats& st) {
    o.emplace_back("camera_triangles_asked", Value(static_cast<std::int64_t>(st.camera_triangles_asked)));
    o.emplace_back("camera_triangles_drawn", Value(static_cast<std::int64_t>(st.camera_triangles_drawn)));
    o.emplace_back("shadow_triangles_asked", Value(static_cast<std::int64_t>(st.shadow_triangles_asked)));
    o.emplace_back("shadow_triangles_drawn", Value(static_cast<std::int64_t>(st.shadow_triangles_drawn)));
    o.emplace_back("triangle_excess", Value(static_cast<std::int64_t>(st.triangle_excess)));
    o.emplace_back("triangle_error", Value(static_cast<double>(st.triangle_error)));
    o.emplace_back("triangle_budget", Value(static_cast<std::int64_t>(st.triangle_budget)));
}

Value store_stats_json(const RenderStats& st) {
    const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    Object o;
    append_triangle_stats(o, st);
    o.emplace_back("store_records", u(st.store_records));
    o.emplace_back("outline_draws", u(st.outline_draws));
    o.emplace_back("store_written", u(st.store_written));
    o.emplace_back("store_bytes", u(st.store_bytes));
    o.emplace_back("store_bytes_peak", u(st.store_bytes_peak));
    o.emplace_back("store_frame_records", u(st.store_frame_records));
    o.emplace_back("store_entered", u(st.store_entered));
    o.emplace_back("store_left", u(st.store_left));
    o.emplace_back("store_waiting", u(st.store_waiting));
    o.emplace_back("store_carried", u(st.store_carried));
    o.emplace_back("store_remade", Value(st.store_remade));
    o.emplace_back("store_compacted", Value(st.store_compacted));
    o.emplace_back("store_unreachable", u(st.store_unreachable));
    o.emplace_back("cull_compared", u(st.cull_compared));
    o.emplace_back("cull_placed", u(st.cull_placed));
    o.emplace_back("cull_rebuilds", u(st.cull_rebuilds));
    o.emplace_back("casters_visited", u(st.casters_visited));
    o.emplace_back("shadow_picks_decided", u(st.shadow_picks_decided));
    o.emplace_back("shadow_casters_decided", u(st.shadow_casters_decided));
    o.emplace_back("sun_boxes_made", u(st.sun_boxes_made));
    o.emplace_back("visible_bytes", u(st.visible_bytes));
    o.emplace_back("visible", u(st.visible));
    o.emplace_back("draws", u(st.draws));
    o.emplace_back("draw_runs", u(st.draw_runs));
    o.emplace_back("run_keys", u(st.run_keys));
    o.emplace_back("run_draws", u(st.run_draws));
    o.emplace_back("culling_frozen", Value(st.culling_frozen));
    append_occlusion_counts(o, st);
    o.emplace_back("sprites", u(st.sprites));
    o.emplace_back("sprite_draws", u(st.sprite_draws));
    return Value(std::move(o));
}

Value occlusion_stats_json(const RenderStats& st) {
    const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    Object o;
    o.emplace_back("on", Value(st.occlusion));
    o.emplace_back("cut", Value(st.occlusion_cut));
    o.emplace_back("paused", Value(st.occlusion_paused));
    o.emplace_back("draws_tested", u(st.occlusion_buckets));
    o.emplace_back("prepass_draws", u(st.occlusion_prepass_draws));
    o.emplace_back("pyramid_levels", u(st.occlusion_pyramid_levels));
    o.emplace_back("tested", u(st.occlusion_tested));
    o.emplace_back("culled", u(st.occlusion_culled));
    o.emplace_back("phase_one", u(st.occlusion_phase_one));
    o.emplace_back("phase_two", u(st.occlusion_phase_two));
    o.emplace_back("tested_triangles", u(st.occlusion_tested_triangles));
    o.emplace_back("culled_triangles", u(st.occlusion_culled_triangles));
    o.emplace_back("phase_one_triangles", u(st.occlusion_phase_one_triangles));
    o.emplace_back("shadows", Value(st.occlusion_shadows));
    o.emplace_back("shadows_paused", Value(st.occlusion_shadows_paused));
    o.emplace_back("shadow_views", u(st.occlusion_shadow_views));
    o.emplace_back("shadow_draws_tested", u(st.occlusion_shadow_buckets));
    o.emplace_back("shadow_froxels", u(st.occlusion_shadow_froxels));
    o.emplace_back("shadow_tested", u(st.occlusion_shadow_casters_tested));
    o.emplace_back("shadow_culled", u(st.occlusion_shadow_casters_culled));
    o.emplace_back("shadow_tested_triangles", u(st.occlusion_shadow_tested_triangles));
    o.emplace_back("shadow_culled_triangles", u(st.occlusion_shadow_culled_triangles));
    o.emplace_back("depth_normals", Value(st.occlusion_depth_normals));
    o.emplace_back("depth_normals_own", Value(st.occlusion_depth_normals_own));
    o.emplace_back("depth_normals_culled", u(st.occlusion_depth_normals_culled));
    o.emplace_back("depth_normals_culled_triangles", u(st.occlusion_depth_normals_culled_triangles));
    return Value(std::move(o));
}

Value portal_stats_json(const RenderStats& st) {
    const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    Object o;
    o.emplace_back("cells", u(st.portal_cells));
    o.emplace_back("cells_visible", u(st.portal_cells_visible));
    o.emplace_back("portals", u(st.portal_portals));
    o.emplace_back("portals_open", u(st.portal_portals_open));
    o.emplace_back("instances_culled", u(st.portal_instances_culled));
    o.emplace_back("walk_steps", u(st.portal_walk_steps));
    o.emplace_back("walk_overflow", Value(st.portal_walk_overflow));
    o.emplace_back("walk_us", Value(st.portal_walk_us));
    o.emplace_back("sun_skipped", Value(st.portal_sun_skipped));
    o.emplace_back("sun_us", Value(st.portal_sun_us));
    o.emplace_back("sun_contact", Value(st.sun_contact));
    o.emplace_back("sun_visibility", Value(st.sun_visibility));
    o.emplace_back("sun_views", u(st.sun_shadow_views_rendered));
    return Value(std::move(o));
}

void register_feature_type(std::string_view type, FeatureFactory factory) { std::lock_guard lock(registry_mutex()); registry()[std::string(type)] = std::move(factory); }
std::vector<std::string> feature_types() { std::lock_guard lock(registry_mutex()); std::vector<std::string> out; for (const auto& [k, v] : registry()) out.push_back(k); return out; }

std::string_view feature_type_name(std::string_view listed) noexcept { return listed == "ScreenSpaceAmbientOcclusion" ? std::string_view("AmbientOcclusion") : listed; }
bool is_feature_entry(const Value& entry, std::string_view type) noexcept {
    const Value* t = entry.find("type");
    return t != nullptr && t->type() == core::json::Type::String && feature_type_name(t->as_string()) == feature_type_name(type);
}
bool feature_entry_active(const Value& entry) noexcept {
    const Value* a = entry.find("active");
    return a == nullptr || a->type() != core::json::Type::Bool || a->as_bool();
}
const Value* listed_feature(const Value& renderer, std::string_view type) noexcept {
    const Value* list = renderer.type() == core::json::Type::Object ? renderer.find("features") : nullptr;
    if (list == nullptr || list->type() != core::json::Type::Array) return nullptr;
    const Value* first = nullptr;
    for (const Value& f : list->as_array()) {
        if (!is_feature_entry(f, type)) continue;
        if (feature_entry_active(f)) return &f;
        if (first == nullptr) first = &f;
    }
    return first;
}

std::unique_ptr<RendererFeature> make_feature(const Value& desc, std::string_view project_folder, std::string& error) {
    const Value* type = desc.find("type");
    if (type == nullptr) { error = "renderer feature without a type"; return nullptr; }
    FeatureFactory factory;
    {
        std::lock_guard lock(registry_mutex());
        const auto it = registry().find(type->as_string());
        if (it == registry().end()) { error = "unknown renderer feature type " + type->as_string(); return nullptr; }
        if (!it->second) { error = "renderer feature type " + type->as_string() + " was registered without a factory"; return nullptr; }  // an error, not std::bad_function_call
        factory = it->second;
    }
    std::unique_ptr<RendererFeature> f = factory(desc, project_folder, error);
    if (f != nullptr) if (const Value* a = desc.find("active")) f->active = a->as_bool();
    return f;
}

bool parse_display_transform(std::string_view name, TonemappingMode& out) noexcept {
    static constexpr std::pair<std::string_view, TonemappingMode> kNames[] = {{"none", TonemappingMode::None}, {"neutral", TonemappingMode::Neutral}, {"aces", TonemappingMode::ACES}, {"filmic", TonemappingMode::Filmic}, {"agx", TonemappingMode::AgX}};
    for (const auto& [n, m] : kNames) if (n == name) { out = m; return true; }
    return false;
}
std::string_view display_transform_name(TonemappingMode mode) noexcept {
    switch (mode) { case TonemappingMode::Neutral: return "neutral"; case TonemappingMode::ACES: return "aces"; case TonemappingMode::Filmic: return "filmic"; case TonemappingMode::AgX: return "agx"; default: return "none"; }
}

bool parse_shadow_level_ends(const Value& value, ShadowLevelEnds& ends) {
    if (value.type() == core::json::Type::String && value.as_string() == "auto") { ends = {}; return true; }
    if (value.type() != core::json::Type::Object || value.as_object().size() != 1) return false;
    const auto& [unit, list] = value.as_object().front();
    ShadowLevelEnds parsed;
    parsed.shares = unit == "shares";
    if (!parsed.shares && unit != "metres") return false;
    if (list.type() != core::json::Type::Array || list.as_array().empty() || list.as_array().size() > parsed.inner.size()) return false;
    double previous = 0;
    std::size_t n = 0;
    for (const Value& v : list.as_array()) {
        if (!v.is_number()) return false;
        const double end = v.as_double();
        if (!(end > previous && end <= kFloatMax) || (parsed.shares && end >= 1)) return false;
        parsed.inner[n++] = end;
        previous = end;
    }
    ends = parsed;
    return true;
}

void render_settings_from_json(const Value& renderer, RenderSettings& s, std::vector<std::string>& issues) {
    if (renderer.type() != core::json::Type::Object) return;
    for (const auto& [name, value] : renderer.as_object()) {
        const std::string& key = name;
        const Value& v = value;
        if (key == "features") continue;
        // a known key with a value of another type, out of a float's range or not one of its names is refused by name
        const auto refuse = [&](std::string_view what) { issues.push_back("renderer: " + key + " takes " + std::string(what)); };
        const auto flag = [&](bool& out) { if (v.type() == core::json::Type::Bool) out = v.as_bool(); else refuse("true or false"); };
        const auto count = [&](std::uint32_t& out) { if (number(v)) out = core::saturate_cast<std::uint32_t>(v.as_double()); else refuse("a number"); };
        const auto real = [&](float& out) { if (number(v) && std::fabs(v.as_double()) <= kFloatMax) out = static_cast<float>(v.as_double()); else refuse("a number within a float's range"); };
        const auto clamped = [&](auto& out, double lo, double hi) { if (number(v)) out = static_cast<std::remove_reference_t<decltype(out)>>(std::clamp(v.as_double(), lo, hi)); else refuse("a number"); };
        const auto choice = [&](std::initializer_list<std::string_view> names) {
            int i = 0;
            for (const std::string_view n : names) { if (v.type() == core::json::Type::String && v.as_string() == n) return i; ++i; }
            std::string list;
            std::size_t at = 0;
            for (const std::string_view n : names) { list += std::string(at == 0 ? "" : at + 1 == names.size() ? " or " : ", ") + std::string(n); ++at; }
            refuse(list);
            return -1;
        };
        int c = 0;
        bool matched = true;  // two chains: MSVC refuses one of more than about 120 branches (C1061)
        if (key == "msaa") count(s.msaa);
        else if (key == "grading") { if ((c = choice({"hdr", "ldr"})) >= 0) s.grading_hdr = c == 0; }
        else if (key == "output_mode") { if ((c = choice({"sdr", "hdr10", "scrgb"})) >= 0) s.output_mode = static_cast<rhi::OutputMode>(c); }
        else if (key == "paper_white") clamped(s.paper_white, 80.0, 500.0);
        else if (key == "lut_size") count(s.lut_size);
        else if (key == "aa_method") { if ((c = choice({"none", "fxaa", "temporal"})) >= 0) s.aa_method = c == 1 ? AaMethod::Fxaa : c == 2 ? AaMethod::Temporal : AaMethod::None; }
        else if (key == "aa_temporal_quality") { if ((c = choice({"low", "high"})) >= 0) s.aa_temporal_quality = c == 0 ? AaTemporalQuality::Low : AaTemporalQuality::High; }
        else if (key == "world_label_budget") clamped(s.world_label_budget, 0.0, 1024.0);
        else if (key == "world_occlusion_rays") clamped(s.world_occlusion_rays, 0.0, 64.0);
        else if (key == "world_panel_scale") clamped(s.world_panel_scale, 0.5, 1.0);
        else if (key == "world_panel_mips") flag(s.world_panel_mips);
        else if (key == "world_text_min_pixels") clamped(s.world_text_min_pixels, 1.0, 256.0);
        else if (key == "aa_sharpness") clamped(s.aa_sharpness, 0.0, 1.0);
        else if (key == "specular_aa") flag(s.specular_aa);
        else if (key == "fxaa") {
            // read only as an alias where the object sets no aa_method: true is fxaa, false leaves any method but fxaa
            bool on = s.aa_method == AaMethod::Fxaa;
            flag(on);
            if (renderer.find("aa_method") == nullptr && v.type() == core::json::Type::Bool) s.aa_method = on ? AaMethod::Fxaa : s.aa_method == AaMethod::Fxaa ? AaMethod::None : s.aa_method;
        }
        else if (key == "post") flag(s.post);
        else if (key == "post_effects") flag(s.post_effects);
        else if (key == "auto_exposure") flag(s.auto_exposure);
        else if (key == "exposure_metering") { if ((c = choice({"histogram", "mean"})) >= 0) s.exposure_metering = c == 0 ? ExposureMeteringMode::Histogram : ExposureMeteringMode::Mean; }
        else if (key == "exposure_metering_stride") clamped(s.exposure_metering_stride, 1.0, 16.0);
        else if (key == "scene_hdr") flag(s.scene_hdr);
        else if (key == "display_transform") { if (v.type() != core::json::Type::String || !parse_display_transform(v.as_string(), s.display_transform)) refuse("none, neutral, aces, filmic or agx"); }
        else if (key == "shadows") flag(s.shadows);
        else if (key == "sun_shadows" && v.type() == core::json::Type::String && v.as_string() == "cascades") { s.sun_shadows = SunShadows::Levels; issues.push_back("renderer: sun_shadows \"cascades\" is now \"levels\" and was read as it (manual 15, \"Shadow levels\")"); }
        else if (key == "sun_shadows") { if ((c = choice({"floor", "levels"})) >= 0) s.sun_shadows = c == 0 ? SunShadows::Floor : SunShadows::Levels; }
        else if (key == "local_shadows") {
            Object mapped;
            if (!legacy_local_shadows(v, mapped)) { issues.push_back("renderer: local_shadows is no setting; set " + std::string(kLocalShadowsKeys)); continue; }
            std::vector<std::string> ignored;
            render_settings_from_json(Value(Object(mapped)), s, ignored);
            issues.push_back("renderer: " + legacy_local_shadows_issue(v.as_string(), mapped));
        }
        else if (key == "shadow_atlas") count(s.shadow_atlas);
        else if (key == "local_shadow_resolution") count(s.local_shadow_resolution);
        else if (key == "local_shadow_atlas") count(s.local_shadow_atlas);
        else if (key == "local_shadow_update_texels") count(s.local_shadow_update_texels);
        else if (key == "local_shadow_cache") flag(s.local_shadow_cache);
        else if (key == "sun_shadow_cache") flag(s.sun_shadow_cache);
        else if (key == "local_shadow_moving_interval") count(s.local_shadow_moving_interval);
        else if (key == "sun_shadow_update") count(s.sun_shadow_update);
        else if (key == "shadow_levels") count(s.shadow_levels);
        else if (key == "shadow_level_ends") {
            if (!parse_shadow_level_ends(v, s.shadow_level_ends)) refuse(kLevelEndsForm);
        }
        else if (key == "shadow_level_resolution") {
            const double d = number(v) ? v.as_double() : 0.0;
            const std::uint32_t side = d >= kShadowLevelFloorTexels && d <= 8192 ? static_cast<std::uint32_t>(d) : 0u;
            if (side != 0 && static_cast<double>(side) == d && (side & (side - 1)) == 0) s.shadow_level_resolution = side;
            else refuse("a power of two from 128 to 8192");
        }
        else if (key == "shadow_distance") real(s.shadow_distance);
        else if (key == "shadow_fade") real(s.shadow_fade);
        else if (key == "shadow_filter") count(s.shadow_filter);
        else if (key == "shadow_straight_edges") flag(s.shadow_straight_edges);
        else if (key == "cascade_lambda" || key == "cascade_split") issues.push_back("renderer: " + key + " is gone: the shadow levels' radii follow the camera, not split fractions (manual 15, \"Shadow levels\")");
        else if (key == "first_cascade_doubled") issues.push_back("renderer: first_cascade_doubled is gone: every level asks for shadow_level_resolution and the suns' half of the atlas halves the largest level first (manual 15, \"Shadow levels\")");
        else if (key == "cascades" || key == "cascade_border" || key == "pcf") {
            const std::string_view now = key == "cascades" ? "shadow_levels" : key == "cascade_border" ? "shadow_fade" : "shadow_filter";
            const bool both = renderer.find(now) != nullptr;
            if (!both && key == "cascade_border") real(s.shadow_fade);
            else if (!both) count(key == "cascades" ? s.shadow_levels : s.shadow_filter);
            issues.push_back("renderer: " + key + " is now " + std::string(now) + (both ? ", which the file also sets and which wins" : " and was read as it") + " (manual 15, \"Shadow levels\")");
        }
        else if (key == "depth_bias" || key == "normal_bias" || key == "point_normal_bias") issues.push_back("renderer: " + key + " is gone: the receiver's bias is one texel of its shadow view (manual 15, \"Receiver bias\")");
        else if (key == "lod_bias") real(s.lod_bias);
        else if (key == "triangle_budget") clamped(s.triangle_budget, 0.0, 2147483647.0);
        else if (key == "mesh_lod_threshold") clamped(s.mesh_lod_threshold, 1.0 / 1024, 1024.0);
        else if (key == "shadow_lod_threshold") clamped(s.shadow_lod_threshold, 0.0, 64.0);
        else if (key == "shadow_lod_groups") flag(s.shadow_lod_groups);
        else if (key == "lod_arrival_fade") flag(s.lod_arrival_fade);
        else if (key == "lod_cross_fade") flag(s.lod_cross_fade);
        else if (key == "lod_dither") { if ((c = choice({"blue_noise", "bayer"})) >= 0) s.lod_dither_blue_noise = c == 0; }
        else if (key == "lod_cross_fade_duration") real(s.lod_cross_fade_duration);
        else if (key == "shader_time_period") { if (number(v) && std::isfinite(v.as_double()) && v.as_double() > 0) s.shader_time_period = v.as_double(); else refuse("a positive number"); }
        else if (key == "frustum_culling") flag(s.frustum_culling);
        else if (key == "indirect") flag(s.indirect);
        else if (key == "draw_count") flag(s.draw_count);
        else if (key == "occlusion") { if ((c = choice({"auto", "on", "off"})) >= 0) s.occlusion = c == 1 ? Occlusion::On : c == 2 ? Occlusion::Off : Occlusion::Auto; }
        else if (key == "portals") { if ((c = choice({"on", "off"})) >= 0) s.portals = c == 1 ? Portals::Off : Portals::On; }
        else if (key == "occlusion_shadows") { if ((c = choice({"auto", "on", "off"})) >= 0) s.occlusion_shadows = c == 1 ? Occlusion::On : c == 2 ? Occlusion::Off : Occlusion::Auto; }
        else if (key == "occlusion_depth_normals") { if ((c = choice({"auto", "on", "off"})) >= 0) s.occlusion_depth_normals = c == 1 ? Occlusion::On : c == 2 ? Occlusion::Off : Occlusion::Auto; }
        else if (key == "cull_stage") { if ((c = choice({"auto", "cpu", "gpu"})) >= 0) s.cull_stage = c == 2 ? CullStage::Gpu : c == 1 ? CullStage::Cpu : CullStage::Auto; }
        else if (key == "reflection_probe_blending") flag(s.reflection_probe_blending);
        else if (key == "reflection_probe_box_projection") flag(s.reflection_probe_box_projection);
        else if (key == "reflection_probe_rotation") flag(s.reflection_probe_rotation);
        else if (key == "planar_probes") clamped(s.planar_probes, 0.0, 4.0);
        else if (key == "planar_probe_max_resolution") clamped(s.planar_probe_max_resolution, 64.0, 2048.0);
        else if (key == "max_reflection_probes") clamped(s.max_reflection_probes, 0.0, 64.0);
        else if (key == "reflection_probe_max_resolution") clamped(s.reflection_probe_max_resolution, 16.0, 2048.0);
        else if (key == "reflection_probe_atlas_max") clamped(s.reflection_probe_atlas_max, 0.0, 16384.0);
        else if (key == "reflection_probe_atlas_format") { if ((c = choice({"rg11b10", "rgba16f"})) >= 0) s.reflection_probe_atlas_rgba16f = c == 1; }
        else if (key == "reflection_probe_every_frame") flag(s.reflection_probe_every_frame);
        else if (key == "requires_depth_texture") flag(s.requires_depth_texture);
        else if (key == "requires_opaque_texture") flag(s.requires_opaque_texture);
        else if (key == "stencil") flag(s.stencil);
        else if (key == "forward_targets") { if ((c = choice({"auto", "depth", "motion"})) >= 0) s.forward_targets = static_cast<ForwardTargets>(c); }
        else if (key == "forward_split") { if ((c = choice({"auto", "always"})) >= 0) s.forward_split = static_cast<ForwardSplit>(c); }
        else if (key == "linear_depth_resolve") { if ((c = choice({"nearest", "farthest", "sample0"})) >= 0) s.linear_depth_resolve = static_cast<LinearDepthResolve>(c); }
        else matched = false;
        if (matched) continue;
        if (key == "metal_quad_guard") flag(s.metal_quad_guard);
        else if (key == "opaque_downsampling") { if ((c = choice({"none", "2x_bilinear", "4x_box", "4x_bilinear"})) >= 0) s.opaque_downsampling = static_cast<std::uint32_t>(c); }
        else if (key == "sh_evaluation") { if ((c = choice({"auto", "per_pixel", "per_vertex", "mixed"})) >= 0) s.sh_evaluation = static_cast<ShEvaluation>(c); }
        else if (key == "additional_lights") { if ((c = choice({"per_pixel", "per_vertex", "disabled"})) >= 0) s.additional_lights = static_cast<AdditionalLights>(c); }
        else if (key == "light_fold") flag(s.light_fold);
        else if (key == "rain_density") clamped(s.rain_density, 0.25, 1.0);
        else if (key == "rain_drops") flag(s.rain_drops);
        else if (key == "rain_impacts") flag(s.rain_impacts);
        else if (key == "rain_decals") flag(s.rain_decals);
        else if (key == "rain_wetness") flag(s.rain_wetness);
        else if (key == "overhead_map") flag(s.overhead_map);
        else if (key == "render_scale") clamped(s.render_scale, static_cast<double>(kRenderScaleMin), 1.0);
        else if (key == "mip_bias") {
            if (v.type() == core::json::Type::String && v.as_string() == "auto") s.mip_bias = kMipBiasAuto;
            else if (number(v)) s.mip_bias = std::clamp(static_cast<float>(v.as_double()), kMipBiasMin, 0.0f);
            else refuse("auto or a number");
        }
        else if (key == "render_scale_filter") { if ((c = choice({"bilinear", "bicubic"})) >= 0) s.render_scale_filter = static_cast<RenderScaleFilter>(c); }
        else if (key == "upscaler") { if ((c = choice({"none", "fsr", "xess"})) >= 0) s.upscaler = static_cast<UpscalerBackend>(c); }
        else if (key == "upscaler_mode") { if ((c = choice({"native_aa", "quality", "balanced", "performance", "ultra_performance"})) >= 0) s.upscaler_mode = static_cast<UpscalerMode>(c); }
        else if (key == "vegetation_density") clamped(s.vegetation_density, 0.25, 1.0);
        else if (key == "vegetation_cells") flag(s.vegetation_cells);
        else if (key == "vegetation_reach") clamped(s.vegetation_reach, 0.25, 1.0);
        else if (key == "vegetation_shadow_sway") clamped(s.vegetation_shadow_sway, 1.0, 8.0);
        else if (key == "vegetation_shadows") flag(s.vegetation_shadows);
        else if (key == "vegetation_stage") { if ((c = choice({"auto", "cpu", "gpu"})) >= 0) s.vegetation_stage = c == 2 ? VegetationStage::Gpu : c == 1 ? VegetationStage::Cpu : VegetationStage::Auto; }
        else if (key == "texture_mip_limit") { count(s.texture_mip_limit); s.texture_mip_limit = std::min(s.texture_mip_limit, kTextureMipLimitMax); }
        else if (key == "max_lights_per_cluster") clamped(s.max_lights_per_cluster, 1.0, 64.0);
        else if (key == "impostors") flag(s.impostors);
        else if (key == "impostor_blend") flag(s.impostor_blend);
        else if (key == "impostor_parallax") flag(s.impostor_parallax);
        else if (key == "impostor_march_steps") clamped(s.impostor_march_steps, 0.0, 32.0);
        else if (key == "impostor_transmission") flag(s.impostor_transmission);
        else if (key == "impostor_wind") flag(s.impostor_wind);
        else if (key == "impostor_cross_fade") flag(s.impostor_cross_fade);
        else if (key == "impostor_frames") clamped(s.impostor_frames, 2.0, 32.0);
        else if (key == "impostor_frame_size") {
            const double d = number(v) ? v.as_double() : 0.0;
            const std::uint32_t size = d >= 16 && d <= 1024 ? static_cast<std::uint32_t>(d) : 0u;
            if (size != 0 && static_cast<double>(size) == d && (size & (size - 1)) == 0) s.impostor_frame_size = size;
            else issues.push_back("renderer: impostor_frame_size must be a power of two from 16 to 1024");
        }
        else if (key == "hlod") flag(s.hlod);
        else if (key == "low_forms") flag(s.low_forms);
        else if (key == "sky_night") flag(s.sky_night);
        else if (key == "sky_gpu_tables") flag(s.sky_gpu_tables);
        else if (key == "sky_table_prefetch") flag(s.sky_table_prefetch);
        else if (key == "terrain") flag(s.terrain);
        else if (key == "terrain_lod") flag(s.terrain_lod);
        else if (key == "terrain_shadows") flag(s.terrain_shadows);
        else if (key == "terrain_lod_distance") clamped(s.terrain_lod_distance, 8.0, 65536.0);
        else if (key == "terrain_layers") flag(s.terrain_layers);
        else if (key == "terrain_layer_size") clamped(s.terrain_layer_size, 0.0, 4096.0);
        else if (key == "terrain_normal_maps") flag(s.terrain_normal_maps);
        else if (key == "terrain_mask_maps") flag(s.terrain_mask_maps);
        else if (key == "terrain_stochastic") flag(s.terrain_stochastic);
        else if (key == "terrain_relief") flag(s.terrain_relief);
        else if (key == "terrain_relief_distance") clamped(s.terrain_relief_distance, 4.0, 48.0);
        else if (key == "terrain_relief_detail") clamped(s.terrain_relief_detail, 0.0, 16.0);
        else if (key == "terrain_relief_step") clamped(s.terrain_relief_step, 0.008, 0.25);
        else if (key == "terrain_colour_distance") clamped(s.terrain_colour_distance, 16.0, 1.0e6);
        else if (key == "terrain_sample") { if (v.type() != core::json::Type::String || !parse_terrain_sample(v.as_string(), s.terrain_sample)) refuse("off, colour or full"); }
        else if (key == "hlod_switch_distance") clamped(s.hlod_switch_distance, 1.0, 1.0e6);
        else if (key == "hlod_fade_width") clamped(s.hlod_fade_width, 0.0, 1.0);
        else if (key == "hlod_cell_size") clamped(s.hlod_cell_size, 1.0, 65536.0);
        else if (key == "hlod_triangle_budget") clamped(s.hlod_triangle_budget, 12.0, 4194304.0);
        else if (key == "anisotropic_filtering") { if (v.type() != core::json::Type::String || !assets::parse_anisotropic_filtering(v.as_string(), s.anisotropic_filtering)) refuse("disable, enable or force"); }
        else if (key == "cloud_march_divisor") {
            const double d = number(v) ? v.as_double() : -1.0;
            if (d == 0 || d == 2 || d == 4 || d == 8) s.cloud_march_divisor = static_cast<std::uint32_t>(d);
            else refuse("0 (the tier's), 2, 4 or 8");
        }
        else if (key == "cloud_march_steps") {
            const double d = number(v) ? v.as_double() : -1.0;
            if (d == 0 || (d >= 8 && d <= 128 && d == std::floor(d))) s.cloud_march_steps = static_cast<std::uint32_t>(d);
            else refuse("0 (the tier's 128, 96 or 64) or a whole number from 8 to 128");
        }
        else if (key == "cloud_history_divisor") {
            const double d = number(v) ? v.as_double() : -1.0;
            if (d == 0 || d == 1 || d == 2) s.cloud_history_divisor = static_cast<std::uint32_t>(d);
            else refuse("0 or 1 (the full resolution) or 2");
        }
        else if (key == "clouds_full_resolution") flag(s.clouds_full_resolution);
        else if (key == "light_shafts") flag(s.light_shafts);
        else if (key == "fog_lights") { if (v.type() != core::json::Type::String || !parse_fog_lights_mode(v.as_string(), s.fog_lights)) refuse("auto, off or on"); }
        else if (key == "cloud_detail") flag(s.cloud_detail);
        else if (key == "cloud_near") flag(s.cloud_near);
        else if (key == "cloud_alto") flag(s.cloud_alto);
        else if (key == "cloud_cirrus") flag(s.cloud_cirrus);
        else if (key == "cloud_far_deck") flag(s.cloud_far_deck);
        else if (key == "cloud_shadows") flag(s.cloud_shadows);
        else if (key == "water_weather_tier") { if (v.type() != core::json::Type::String || !parse_water_weather_tier(v.as_string(), s.water_weather_tier)) refuse("auto, low, medium or high"); }
        else if (key == "ao_thickness") {
            const double metres = number(v) ? v.as_double() : 0.0;
            if (metres >= static_cast<double>(std::numeric_limits<float>::denorm_min()) && metres <= kFloatMax) s.ao_thickness = static_cast<float>(metres);
            else {
                s.ao_thickness = kAoThickness;
                refuse("a finite positive thickness in metres, using the default");
            }
        }
        else if (key == "ambient_occlusion") { if (v.type() != core::json::Type::String || !parse_ambient_occlusion_form(v.as_string(), s.ambient_occlusion)) refuse("off, half or full"); }
        else if (key == "scene_clipmap") { if (v.type() != core::json::Type::String || !parse_scene_clipmap_tier(v.as_string(), s.scene_clipmap)) refuse("off, low, medium or high"); }
        else if (key == "final_gather") {
            if (v.type() != core::json::Type::String) refuse("off, medium or high");
            else if (v.as_string() == "off") s.final_gather = FinalGather::Off;
            else if (v.as_string() == "medium") s.final_gather = FinalGather::Medium;
            else if (v.as_string() == "high") s.final_gather = FinalGather::High;
            else refuse("off, medium or high");
        }
        else if (key == "final_gather_distance") clamped(s.final_gather_distance, 0.5, 64.0);
        else if (key == "final_gather_thickness") clamped(s.final_gather_thickness, 0.02, 2.0);
        else if (key == "final_gather_temporal") flag(s.final_gather_temporal);
        else if (key == "final_gather_split") flag(s.final_gather_split);
        else if (key == "final_gather_samples") {
            const double n = number(v) ? v.as_double() : 0;
            if (n == 1 || n == 2 || n == 4 || n == 8) s.final_gather_samples = static_cast<std::uint32_t>(n);
            else refuse("1, 2, 4 or 8");
        }
        else if (key == "sky_visibility") flag(s.sky_visibility);
        else if (key == "local_visibility") flag(s.local_visibility);
        else if (key == "gi_bounce") { if (v.type() != core::json::Type::String || !parse_gi_bounce(v.as_string(), s.gi_bounce)) refuse("off, vertex or pixel"); }
        else if (key == "reflections") { if (v.type() != core::json::Type::String || !parse_reflections_tier(v.as_string(), s.reflections)) refuse("off, half or full"); }
        else if (key == "reflections_world") flag(s.reflections_world);
        else if (key == "reflections_transparent") flag(s.reflections_transparent);
        else if (key == "reflections_roughness") clamped(s.reflections_roughness, 0.0, 1.0);
        else if (key == "reflections_strength") clamped(s.reflections_strength, 0.0, 1.0);
        else if (key == "reflections_distance") clamped(s.reflections_distance, 1.0, 1000.0);
        else if (key == "reflections_thickness") clamped(s.reflections_thickness, 0.01, 10.0);
        else if (key == "depth_normals_prepass") flag(s.depth_normals_prepass);
        else if (key == "sun_visibility") flag(s.sun_visibility);
        else if (key == "prepass_depth") flag(s.prepass_depth);
        else if (key == "depth_equal") flag(s.depth_equal);
        else if (key == "shadow_penumbra") { if (v.type() != core::json::Type::String || !parse_shadow_penumbra_tier(v.as_string(), s.shadow_penumbra)) refuse("off, medium or high"); }
        else if (key == "contact_shadows") { if (v.type() != core::json::Type::String || !parse_contact_shadows_tier(v.as_string(), s.contact_shadows)) refuse("off, medium or high"); }
        else if (key == "skin_scatter") { if (v.type() != core::json::Type::String || !parse_skin_scatter_tier(v.as_string(), s.skin_scatter)) refuse("lookup, medium or high"); }
        else if (key == "contact_shadow_length") clamped(s.contact_shadow_length, 0.02, 2.0);
        else if (key == "contact_shadow_thickness") clamped(s.contact_shadow_thickness, 0.005, 0.5);
        else if (key == "contact_shadows_temporal") flag(s.contact_shadows_temporal);
        else if (key == "water_wet_banks") flag(s.water_wet_banks);
        else if (key == "water_surface_detail") { if (v.type() != core::json::Type::String || !parse_water_surface_detail(v.as_string(), s.water_surface_detail)) refuse("auto, low or full"); }
        else issues.push_back(std::string(kUnknownKeyIssue) + key);
    }
    if (const Value* low = renderer.find("low_forms"); low != nullptr && low->type() == core::json::Type::Bool && renderer.find("terrain_lod_distance") == nullptr)
        s.terrain_lod_distance = low->as_bool() ? kLowTerrainLodDistance : RenderSettings{}.terrain_lod_distance;
}

Value render_settings_to_json(const RenderSettings& s) {
    Object o;
    o.emplace_back("msaa", Value(static_cast<std::int64_t>(s.msaa)));
    o.emplace_back("grading", Value(s.grading_hdr ? "hdr" : "ldr"));
    o.emplace_back("output_mode", Value(s.output_mode == rhi::OutputMode::HDR10 ? "hdr10" : s.output_mode == rhi::OutputMode::ScRGB ? "scrgb" : "sdr"));
    o.emplace_back("paper_white", Value(static_cast<double>(s.paper_white)));
    o.emplace_back("lut_size", Value(static_cast<std::int64_t>(s.lut_size)));
    o.emplace_back("aa_method", Value(s.aa_method == AaMethod::Fxaa ? "fxaa" : s.aa_method == AaMethod::Temporal ? "temporal" : "none"));
    o.emplace_back("aa_temporal_quality", Value(s.aa_temporal_quality == AaTemporalQuality::High ? "high" : "low"));
    o.emplace_back("world_label_budget", Value(static_cast<int>(s.world_label_budget)));
    o.emplace_back("world_occlusion_rays", Value(static_cast<int>(s.world_occlusion_rays)));
    o.emplace_back("world_panel_scale", Value(static_cast<double>(s.world_panel_scale)));
    o.emplace_back("world_panel_mips", Value(s.world_panel_mips));
    o.emplace_back("world_text_min_pixels", Value(static_cast<double>(s.world_text_min_pixels)));
    o.emplace_back("aa_sharpness", Value(static_cast<double>(s.aa_sharpness)));
    o.emplace_back("specular_aa", Value(s.specular_aa));
    o.emplace_back("post", Value(s.post));
    o.emplace_back("auto_exposure", Value(s.auto_exposure));
    o.emplace_back("exposure_metering", Value(s.exposure_metering == ExposureMeteringMode::Mean ? "mean" : "histogram"));
    o.emplace_back("exposure_metering_stride", Value(static_cast<std::int64_t>(s.exposure_metering_stride)));
    o.emplace_back("scene_hdr", Value(s.scene_hdr));
    o.emplace_back("display_transform", Value(std::string(display_transform_name(s.display_transform))));
    o.emplace_back("post_effects", Value(s.post_effects));
    o.emplace_back("shadows", Value(s.shadows));
    o.emplace_back("sun_shadows", Value(s.sun_shadows == SunShadows::Floor ? "floor" : "levels"));
    o.emplace_back("shadow_atlas", Value(static_cast<std::int64_t>(s.shadow_atlas)));
    o.emplace_back("local_shadow_resolution", Value(static_cast<std::int64_t>(s.local_shadow_resolution)));
    o.emplace_back("local_shadow_atlas", Value(static_cast<std::int64_t>(s.local_shadow_atlas)));
    o.emplace_back("local_shadow_update_texels", Value(static_cast<std::int64_t>(s.local_shadow_update_texels)));
    o.emplace_back("local_shadow_cache", Value(s.local_shadow_cache));
    o.emplace_back("sun_shadow_cache", Value(s.sun_shadow_cache));
    o.emplace_back("local_shadow_moving_interval", Value(static_cast<std::int64_t>(s.local_shadow_moving_interval)));
    o.emplace_back("sun_shadow_update", Value(static_cast<std::int64_t>(s.sun_shadow_update)));
    o.emplace_back("shadow_levels", Value(static_cast<std::int64_t>(s.shadow_levels)));
    o.emplace_back("shadow_level_ends", level_ends_json(s.shadow_level_ends));
    o.emplace_back("shadow_level_resolution", Value(static_cast<std::int64_t>(s.shadow_level_resolution)));
    o.emplace_back("shadow_distance", Value(static_cast<double>(s.shadow_distance)));
    o.emplace_back("shadow_fade", Value(static_cast<double>(s.shadow_fade)));
    o.emplace_back("shadow_filter", Value(static_cast<std::int64_t>(s.shadow_filter)));
    o.emplace_back("shadow_straight_edges", Value(s.shadow_straight_edges));
    o.emplace_back("lod_bias", Value(static_cast<double>(s.lod_bias)));
    o.emplace_back("triangle_budget", Value(static_cast<std::int64_t>(s.triangle_budget)));
    o.emplace_back("mesh_lod_threshold", Value(static_cast<double>(s.mesh_lod_threshold)));
    o.emplace_back("shadow_lod_threshold", Value(static_cast<double>(s.shadow_lod_threshold)));
    o.emplace_back("shadow_lod_groups", Value(s.shadow_lod_groups));
    o.emplace_back("lod_arrival_fade", Value(s.lod_arrival_fade));
    o.emplace_back("lod_cross_fade", Value(s.lod_cross_fade));
    o.emplace_back("lod_dither", Value(s.lod_dither_blue_noise ? "blue_noise" : "bayer"));
    o.emplace_back("anisotropic_filtering", Value(std::string(assets::anisotropic_filtering_name(s.anisotropic_filtering))));
    o.emplace_back("lod_cross_fade_duration", Value(static_cast<double>(s.lod_cross_fade_duration)));
    o.emplace_back("shader_time_period", Value(s.shader_time_period));
    o.emplace_back("frustum_culling", Value(s.frustum_culling));
    o.emplace_back("indirect", Value(s.indirect));
    o.emplace_back("draw_count", Value(s.draw_count));
    o.emplace_back("cull_stage", Value(s.cull_stage == CullStage::Gpu ? "gpu" : s.cull_stage == CullStage::Cpu ? "cpu" : "auto"));
    o.emplace_back("occlusion", Value(s.occlusion == Occlusion::On ? "on" : s.occlusion == Occlusion::Off ? "off" : "auto"));
    o.emplace_back("portals", Value(s.portals == Portals::Off ? "off" : "on"));
    o.emplace_back("occlusion_shadows", Value(s.occlusion_shadows == Occlusion::On ? "on" : s.occlusion_shadows == Occlusion::Off ? "off" : "auto"));
    o.emplace_back("occlusion_depth_normals", Value(s.occlusion_depth_normals == Occlusion::On ? "on" : s.occlusion_depth_normals == Occlusion::Off ? "off" : "auto"));
    o.emplace_back("reflection_probe_blending", Value(s.reflection_probe_blending));
    o.emplace_back("reflection_probe_box_projection", Value(s.reflection_probe_box_projection));
    o.emplace_back("reflection_probe_rotation", Value(s.reflection_probe_rotation));
    o.emplace_back("planar_probes", Value(static_cast<std::int64_t>(s.planar_probes)));
    o.emplace_back("planar_probe_max_resolution", Value(static_cast<std::int64_t>(s.planar_probe_max_resolution)));
    o.emplace_back("max_reflection_probes", Value(static_cast<std::int64_t>(s.max_reflection_probes)));
    o.emplace_back("reflection_probe_max_resolution", Value(static_cast<std::int64_t>(s.reflection_probe_max_resolution)));
    o.emplace_back("reflection_probe_atlas_max", Value(static_cast<std::int64_t>(s.reflection_probe_atlas_max)));
    o.emplace_back("reflection_probe_atlas_format", Value(s.reflection_probe_atlas_rgba16f ? "rgba16f" : "rg11b10"));
    o.emplace_back("reflection_probe_every_frame", Value(s.reflection_probe_every_frame));
    o.emplace_back("requires_depth_texture", Value(s.requires_depth_texture));
    o.emplace_back("requires_opaque_texture", Value(s.requires_opaque_texture));
    if (s.stencil) o.emplace_back("stencil", Value(true));
    static const char* const targets[] = {"auto", "depth", "motion"};
    o.emplace_back("forward_targets", Value(targets[static_cast<int>(s.forward_targets)]));
    o.emplace_back("forward_split", Value(s.forward_split == ForwardSplit::Always ? "always" : "auto"));
    static const char* const depth_resolve[] = {"nearest", "farthest", "sample0"};
    o.emplace_back("linear_depth_resolve", Value(depth_resolve[static_cast<int>(s.linear_depth_resolve)]));
    o.emplace_back("metal_quad_guard", Value(s.metal_quad_guard));
    static const char* const downsampling[] = {"none", "2x_bilinear", "4x_box", "4x_bilinear"};
    o.emplace_back("opaque_downsampling", Value(downsampling[std::min(s.opaque_downsampling, 3u)]));
    static const char* const sh[] = {"auto", "per_pixel", "per_vertex", "mixed"};
    o.emplace_back("sh_evaluation", Value(sh[static_cast<int>(s.sh_evaluation)]));
    static const char* const additional[] = {"per_pixel", "per_vertex", "disabled"};
    o.emplace_back("additional_lights", Value(additional[static_cast<int>(s.additional_lights)]));
    o.emplace_back("max_lights_per_cluster", Value(static_cast<std::int64_t>(s.max_lights_per_cluster)));
    o.emplace_back("light_fold", Value(s.light_fold));
    o.emplace_back("rain_density", Value(static_cast<double>(s.rain_density)));
    o.emplace_back("rain_drops", Value(s.rain_drops));
    o.emplace_back("rain_impacts", Value(s.rain_impacts));
    o.emplace_back("rain_decals", Value(s.rain_decals));
    o.emplace_back("rain_wetness", Value(s.rain_wetness));
    o.emplace_back("overhead_map", Value(s.overhead_map));
    o.emplace_back("render_scale", Value(static_cast<double>(s.render_scale)));
    o.emplace_back("render_scale_filter", Value(s.render_scale_filter == RenderScaleFilter::Bilinear ? "bilinear" : "bicubic"));
    o.emplace_back("mip_bias", s.mip_bias == kMipBiasAuto ? Value("auto") : Value(static_cast<double>(s.mip_bias)));
    o.emplace_back("upscaler", Value(upscaler_name(s.upscaler)));
    o.emplace_back("upscaler_mode", Value(upscaler_mode_name(s.upscaler_mode)));
    o.emplace_back("vegetation_density", Value(static_cast<double>(s.vegetation_density)));
    o.emplace_back("vegetation_cells", Value(s.vegetation_cells));
    o.emplace_back("vegetation_reach", Value(static_cast<double>(s.vegetation_reach)));
    o.emplace_back("vegetation_shadow_sway", Value(static_cast<double>(s.vegetation_shadow_sway)));
    o.emplace_back("vegetation_shadows", Value(s.vegetation_shadows));
    o.emplace_back("vegetation_stage", Value(s.vegetation_stage == VegetationStage::Gpu ? "gpu" : s.vegetation_stage == VegetationStage::Cpu ? "cpu" : "auto"));
    o.emplace_back("texture_mip_limit", Value(static_cast<std::int64_t>(s.texture_mip_limit)));
    o.emplace_back("impostors", Value(s.impostors));
    o.emplace_back("impostor_blend", Value(s.impostor_blend));
    o.emplace_back("impostor_parallax", Value(s.impostor_parallax));
    o.emplace_back("impostor_march_steps", Value(static_cast<std::int64_t>(s.impostor_march_steps)));
    o.emplace_back("impostor_transmission", Value(s.impostor_transmission));
    o.emplace_back("impostor_wind", Value(s.impostor_wind));
    o.emplace_back("impostor_cross_fade", Value(s.impostor_cross_fade));
    o.emplace_back("impostor_frames", Value(static_cast<std::int64_t>(s.impostor_frames)));
    o.emplace_back("impostor_frame_size", Value(static_cast<std::int64_t>(s.impostor_frame_size)));
    o.emplace_back("water_weather_tier", Value(std::string(water_weather_tier_name(s.water_weather_tier))));
    o.emplace_back("ao_thickness", Value(static_cast<double>(s.ao_thickness)));
    o.emplace_back("ambient_occlusion", Value(std::string(ambient_occlusion_form_name(s.ambient_occlusion))));
    o.emplace_back("scene_clipmap", Value(std::string(scene_clipmap_tier_name(s.scene_clipmap))));
    o.emplace_back("final_gather", Value(std::string(final_gather_name(s.final_gather))));
    o.emplace_back("final_gather_distance", Value(static_cast<double>(s.final_gather_distance)));
    o.emplace_back("final_gather_thickness", Value(static_cast<double>(s.final_gather_thickness)));
    o.emplace_back("final_gather_temporal", Value(s.final_gather_temporal));
    o.emplace_back("final_gather_split", Value(s.final_gather_split));
    o.emplace_back("final_gather_samples", Value(static_cast<std::int64_t>(s.final_gather_samples)));
    o.emplace_back("sky_visibility", Value(s.sky_visibility));
    o.emplace_back("local_visibility", Value(s.local_visibility));
    o.emplace_back("gi_bounce", Value(std::string(gi_bounce_name(s.gi_bounce))));
    o.emplace_back("reflections", Value(std::string(reflections_tier_name(s.reflections))));
    o.emplace_back("reflections_world", Value(s.reflections_world));
    o.emplace_back("reflections_transparent", Value(s.reflections_transparent));
    o.emplace_back("reflections_roughness", Value(static_cast<double>(s.reflections_roughness)));
    o.emplace_back("reflections_strength", Value(static_cast<double>(s.reflections_strength)));
    o.emplace_back("reflections_distance", Value(static_cast<double>(s.reflections_distance)));
    o.emplace_back("reflections_thickness", Value(static_cast<double>(s.reflections_thickness)));
    o.emplace_back("depth_normals_prepass", Value(s.depth_normals_prepass));
    o.emplace_back("sun_visibility", Value(s.sun_visibility));
    o.emplace_back("prepass_depth", Value(s.prepass_depth));
    o.emplace_back("depth_equal", Value(s.depth_equal));
    o.emplace_back("shadow_penumbra", Value(std::string(shadow_penumbra_tier_name(s.shadow_penumbra))));
    o.emplace_back("contact_shadows", Value(std::string(contact_shadows_tier_name(s.contact_shadows))));
    o.emplace_back("skin_scatter", Value(std::string(skin_scatter_tier_name(s.skin_scatter))));
    o.emplace_back("contact_shadow_length", Value(static_cast<double>(s.contact_shadow_length)));
    o.emplace_back("contact_shadow_thickness", Value(static_cast<double>(s.contact_shadow_thickness)));
    o.emplace_back("contact_shadows_temporal", Value(s.contact_shadows_temporal));
    o.emplace_back("low_forms", Value(s.low_forms));
    o.emplace_back("cloud_march_divisor", Value(static_cast<std::int64_t>(s.cloud_march_divisor)));
    o.emplace_back("cloud_march_steps", Value(static_cast<std::int64_t>(s.cloud_march_steps)));
    o.emplace_back("cloud_history_divisor", Value(static_cast<std::int64_t>(s.cloud_history_divisor)));
    o.emplace_back("water_wet_banks", Value(s.water_wet_banks));
    o.emplace_back("water_surface_detail", Value(std::string(water_surface_detail_name(s.water_surface_detail))));
    o.emplace_back("clouds_full_resolution", Value(s.clouds_full_resolution));
    o.emplace_back("light_shafts", Value(s.light_shafts));
    o.emplace_back("fog_lights", Value(std::string(fog_lights_mode_name(s.fog_lights))));
    o.emplace_back("cloud_detail", Value(s.cloud_detail));
    o.emplace_back("cloud_near", Value(s.cloud_near));
    o.emplace_back("cloud_alto", Value(s.cloud_alto));
    o.emplace_back("cloud_cirrus", Value(s.cloud_cirrus));
    o.emplace_back("cloud_far_deck", Value(s.cloud_far_deck));
    o.emplace_back("cloud_shadows", Value(s.cloud_shadows));
    o.emplace_back("hlod", Value(s.hlod));
    o.emplace_back("sky_night", Value(s.sky_night));
    o.emplace_back("sky_gpu_tables", Value(s.sky_gpu_tables));
    o.emplace_back("sky_table_prefetch", Value(s.sky_table_prefetch));
    o.emplace_back("terrain", Value(s.terrain));
    o.emplace_back("terrain_lod", Value(s.terrain_lod));
    o.emplace_back("terrain_shadows", Value(s.terrain_shadows));
    o.emplace_back("terrain_lod_distance", Value(static_cast<double>(s.terrain_lod_distance)));
    o.emplace_back("terrain_layers", Value(s.terrain_layers));
    o.emplace_back("terrain_layer_size", Value(static_cast<std::int64_t>(s.terrain_layer_size)));
    o.emplace_back("terrain_normal_maps", Value(s.terrain_normal_maps));
    o.emplace_back("terrain_mask_maps", Value(s.terrain_mask_maps));
    o.emplace_back("terrain_stochastic", Value(s.terrain_stochastic));
    o.emplace_back("terrain_relief", Value(s.terrain_relief));
    o.emplace_back("terrain_relief_distance", Value(static_cast<double>(s.terrain_relief_distance)));
    o.emplace_back("terrain_relief_detail", Value(static_cast<std::int64_t>(s.terrain_relief_detail)));
    o.emplace_back("terrain_relief_step", Value(static_cast<double>(s.terrain_relief_step)));
    o.emplace_back("terrain_colour_distance", Value(static_cast<double>(s.terrain_colour_distance)));
    o.emplace_back("terrain_sample", Value(std::string(terrain_sample_name(s.terrain_sample))));
    o.emplace_back("hlod_switch_distance", Value(static_cast<double>(s.hlod_switch_distance)));
    o.emplace_back("hlod_fade_width", Value(static_cast<double>(s.hlod_fade_width)));
    o.emplace_back("hlod_cell_size", Value(static_cast<double>(s.hlod_cell_size)));
    o.emplace_back("hlod_triangle_budget", Value(static_cast<std::int64_t>(s.hlod_triangle_budget)));
    o.emplace_back("features", Value(Array{}));
    return Value(std::move(o));
}

Value quality_preset(std::string_view tier) {
    Object o;
    o.emplace_back("world_label_budget", Value(tier == "low" || tier == "deck" ? 256 : 1024));
    o.emplace_back("world_occlusion_rays", Value(tier == "low" || tier == "deck" ? 16 : tier == "medium" ? 32 : 64));
    o.emplace_back("world_panel_scale", Value(tier == "low" || tier == "deck" ? 0.5 : 1.0));
    o.emplace_back("world_panel_mips", Value(tier != "low" && tier != "deck"));
    o.emplace_back("world_text_min_pixels", Value(tier == "low" || tier == "deck" ? 12 : tier == "medium" ? 8 : 6));
    if (tier == "medium" || tier == "high") o.emplace_back("occlusion", Value("auto"));
    if (tier == "medium") o.emplace_back("final_gather_samples", Value(4));
    // every tier reads its probes box projected and blended (manual 15, "Reflection probes")
    if (tier == "low" || tier == "deck" || tier == "medium" || tier == "high") {
        o.emplace_back("reflection_probe_blending", Value(true));
        o.emplace_back("reflection_probe_box_projection", Value(true));
    }
    if (tier == "low" || tier == "deck") {
        // conservative starting values of the low tier
        o.emplace_back("max_reflection_probes", Value(static_cast<std::int64_t>(8)));
        // one placed mirror of 512 pixels (manual 15, "Planar reflection probes")
        o.emplace_back("planar_probes", Value(static_cast<std::int64_t>(1)));
        o.emplace_back("planar_probe_max_resolution", Value(static_cast<std::int64_t>(512)));
        o.emplace_back("reflection_probe_max_resolution", Value(static_cast<std::int64_t>(64)));
        o.emplace_back("reflection_probe_atlas_max", Value(static_cast<std::int64_t>(2048)));
        o.emplace_back("reflection_probe_atlas_format", Value("rg11b10"));
        o.emplace_back("reflection_probe_every_frame", Value(false));
        o.emplace_back("requires_depth_texture", Value(tier == "deck"));
        o.emplace_back("requires_opaque_texture", Value(tier == "deck"));
        // The half-size opaque copy softens refraction and heat haze (manual 15, "Particles", paragraph "Camera copies").
        o.emplace_back("opaque_downsampling", Value("2x_bilinear"));
        // Evaluate the ambient probe once per vertex to save pixel work. Keep eight lights per cluster.
        o.emplace_back("sh_evaluation", Value("per_vertex"));
        o.emplace_back("max_lights_per_cluster", Value(static_cast<std::int64_t>(8)));
        // Impostors: eight frames per side at 64 texels, the nearest frame without the parallax step.
        o.emplace_back("impostor_frames", Value(static_cast<std::int64_t>(8)));
        o.emplace_back("impostor_frame_size", Value(static_cast<std::int64_t>(64)));
        o.emplace_back("impostor_blend", Value(false));
        o.emplace_back("impostor_parallax", Value(false));
        o.emplace_back("impostor_march_steps", Value(static_cast<std::int64_t>(0)));
        // Far-field proxies: half the desktop triangles per cell and the switch three cells' halves nearer
        o.emplace_back("hlod_triangle_budget", Value(static_cast<std::int64_t>(2048)));
        o.emplace_back("hlod_switch_distance", Value(384.0));
        // the terrain: each level reaches half as far, a quarter of the desktop's vertices
        o.emplace_back("terrain_lod_distance", Value(static_cast<double>(kLowTerrainLodDistance)));
        // the layers' normal maps off and the colour map from 600 m (the low profile compiles no normal map read)
        o.emplace_back("terrain_normal_maps", Value(false));
        // the layers' mask maps and the height blend off: the bilinear blend, as the deck tier takes it too
        o.emplace_back("terrain_mask_maps", Value(false));
        // stochastic layer sampling off: plain tiling, as the low and deck tiers take it
        o.emplace_back("terrain_stochastic", Value(false));
        // the layers with a depth join by their heights near the camera, without a step and without the relief's points
        o.emplace_back("terrain_relief", Value(false));
        o.emplace_back("terrain_relief_detail", Value(static_cast<std::int64_t>(1)));
        o.emplace_back("terrain_colour_distance", Value(600.0));
        o.emplace_back("terrain_layer_size", Value(static_cast<std::int64_t>(128)));
        o.emplace_back("terrain_sample", Value("colour"));
        // Auto exposure: the histogram reads every fourth pixel along x and y (manual 15, "Auto exposure")
        o.emplace_back("exposure_metering_stride", Value(static_cast<std::int64_t>(4)));
        // Ambient occlusion: material occlusion alone, no prepass and no pyramid (manual 15, "Ambient occlusion")
        o.emplace_back("ambient_occlusion", Value("off"));
        // Depth-normals prepass and screen-space contact shadows off in low (manual 15, "Depth", "Contact shadows")
        o.emplace_back("depth_normals_prepass", Value(false));
        o.emplace_back("sun_visibility", Value(false));
        // Mesh levels at two drawn pixels of error, at the tier's render scale (manual 15, "When a level switches")
        o.emplace_back("mesh_lod_threshold", Value(2.6666667));
        o.emplace_back("shadow_penumbra", Value("off"));
        o.emplace_back("contact_shadows", Value("off"));
        // no traced reflections: the probes and the sky (manual 15, "Traced reflections")
        o.emplace_back("reflections", Value("off"));
        o.emplace_back("skin_scatter", Value("lookup"));
        // Scene clipmap: 64 voxels a level side, 32 rays, a slower refresh (manual 15, "Scene clipmap")
        o.emplace_back("scene_clipmap", Value("low"));
        // the water and weather tier (manual 37, "Quality tiers and the sampled sea")
        o.emplace_back("water_weather_tier", Value("low"));
        // the shadows' low tier (manual 15, "Shadow levels"): the same stability, the narrow filter, a quarter of the atlas, levels of 1024 or less
        o.emplace_back("shadow_atlas", Value(static_cast<std::int64_t>(2048)));
        o.emplace_back("shadow_level_resolution", Value(static_cast<std::int64_t>(1024)));
        // spot and point faces up to 256 texels in a local atlas of at most 1024, an eighth of the desktop's redraw a frame (manual 15, "Local light shadows")
        o.emplace_back("local_shadow_resolution", Value(static_cast<std::int64_t>(256)));
        o.emplace_back("local_shadow_atlas", Value(static_cast<std::int64_t>(1024)));
        o.emplace_back("local_shadow_update_texels", Value(static_cast<std::int64_t>(1048576)));
        o.emplace_back("local_shadow_moving_interval", Value(static_cast<std::int64_t>(2)));
        // the sun's moving tiles every 1, 2, 4 and 8 frames from the inner level out (manual 15, "Sun shadow cache")
        o.emplace_back("sun_shadow_update", Value(static_cast<std::int64_t>(8)));
        o.emplace_back("shadow_filter", Value(static_cast<std::int64_t>(1)));
        o.emplace_back("low_forms", Value(true));
        // the density and memory levers: half the rain and the vegetation, every texture chain from its second mip
        o.emplace_back("rain_density", Value(0.5));
        o.emplace_back("vegetation_density", Value(0.5));
        o.emplace_back("texture_mip_limit", Value(static_cast<std::int64_t>(1)));
        // the scene at three quarters of the frame's sides, the screen panels native (manual 15, "Render scale")
        o.emplace_back("render_scale", Value(0.75));
    } else if (tier == "medium") {
        o.emplace_back("aa_temporal_quality", Value("high"));
        // the medium memory tier's shadow atlas cap, its levels of 1024 or less, and the water and weather tier of the same name
        o.emplace_back("shadow_atlas", Value(static_cast<std::int64_t>(2048)));
        o.emplace_back("shadow_level_resolution", Value(static_cast<std::int64_t>(1024)));
        o.emplace_back("local_shadow_resolution", Value(static_cast<std::int64_t>(512)));
        o.emplace_back("local_shadow_update_texels", Value(static_cast<std::int64_t>(2097152)));
        o.emplace_back("sun_shadow_update", Value(static_cast<std::int64_t>(4)));
        o.emplace_back("water_weather_tier", Value("medium"));
        o.emplace_back("rain_density", Value(0.75));
        o.emplace_back("vegetation_density", Value(0.75));
        o.emplace_back("impostor_march_steps", Value(static_cast<std::int64_t>(16)));
        // the middle forms: one horizon slice a frame, the clipmap's 96 voxels, main-light contact shadows (manual 15, "Ambient occlusion", "Scene clipmap", "Contact shadows")
        o.emplace_back("ambient_occlusion", Value("half"));
        o.emplace_back("scene_clipmap", Value("medium"));
        o.emplace_back("depth_normals_prepass", Value(true));
        o.emplace_back("sun_visibility", Value(false));
        o.emplace_back("mesh_lod_threshold", Value(1.4142135));
        o.emplace_back("shadow_penumbra", Value("medium"));
        o.emplace_back("contact_shadows", Value("medium"));
        o.emplace_back("skin_scatter", Value("medium"));
        // a reflection ray for every second pixel along each axis, up to a satin surface (manual 15, "Traced reflections")
        o.emplace_back("reflections", Value("half"));
        o.emplace_back("reflections_roughness", Value(0.4));
        o.emplace_back("reflections_transparent", Value(false));
        o.emplace_back("planar_probes", Value(static_cast<std::int64_t>(1)));
        o.emplace_back("planar_probe_max_resolution", Value(static_cast<std::int64_t>(1024)));
    } else if (tier == "high") {
        o.emplace_back("reflections", Value("full"));
    }
    // slanted surfaces keep their texture detail (manual 15, "Texture samplers")
    if (tier == "medium" || tier == "high") o.emplace_back("anisotropic_filtering", Value("force"));
    return Value(std::move(o));
}

std::string_view engine_default_tier(std::string_view profile, std::string_view family) noexcept {
    if (family == "mobile" || profile == "low") return "low";
    return profile == "deck" ? "deck" : "high";
}

namespace {
bool engine_tier(std::string_view t) noexcept { return std::find(std::begin(kQualityTiers), std::end(kQualityTiers), t) != std::end(kQualityTiers); }
const Value* member(const Value* v, std::string_view key) { return v != nullptr && v->type() == core::json::Type::Object ? v->find(key) : nullptr; }
const Value* project_tier_block(const Value& project_settings, std::string_view tier) {
    const Value* t = member(member(&project_settings, "quality"), "tiers");
    const Value* b = member(t, tier);
    return b != nullptr && b->type() == core::json::Type::Object ? b : nullptr;
}
bool known_tier(const Value& project_settings, std::string_view t) { return engine_tier(t) || project_tier_block(project_settings, t) != nullptr; }
std::string string_of(const Value* v) { return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(); }
// The tier the project's or a profile's quality.default names; empty for none, "auto" and an unknown one.
std::string named_tier(const Value& project_settings, const Value* settings) {
    const std::string d = string_of(member(member(settings, "quality"), "default"));
    return d != "auto" && known_tier(project_settings, d) ? d : std::string();
}
// The reflection keys a preset sets where the project or the profile names an engine tier or a tier with a base; the others keep the probes they had (manual 15, "Quality tiers").
constexpr std::string_view kNamedTierKeys[] = {"reflections", "reflections_roughness", "reflections_transparent", "reflection_probe_blending", "reflection_probe_box_projection"};
constexpr std::int64_t kUnnamedLowProbeAtlas = 1024;
Value preset_in_force(std::string_view tier, bool named) {
    Value preset = quality_preset(tier);
    if (named) return preset;
    Object o;
    for (const auto& [k, v] : preset.as_object())
        if (std::find(std::begin(kNamedTierKeys), std::end(kNamedTierKeys), k) == std::end(kNamedTierKeys)) o.emplace_back(k, k == "reflection_probe_atlas_max" ? Value(kUnnamedLowProbeAtlas) : v);
    return Value(std::move(o));
}
// A tier block's key whose state is under the key's tier floor: the message, else empty.
std::string under_floor(const std::string& key, const Value& value) {
    const RenderFeatureKey* rk = key.find('.') != std::string::npos ? find_render_feature_key(key) : render_feature_key_of_setting(key);
    if (rk == nullptr) return {};
    std::string state = value.type() == core::json::Type::String ? value.as_string() : core::json::write_line(value);
    while (!state.empty() && (state.back() == '\n' || state.back() == ' ')) state.pop_back();
    if (!render_feature_state_under_floor(*rk, state)) return {};
    return "key " + key + " = " + state + " is under the tier floor of " + std::string(rk->key) + " (" + (rk->debug ? std::string("a debug key") : "floor " + std::string(rk->off)) + ")";
}
// A tier block's keys as renderer keys: a registered settings key ("shadows.filter") names its setting ("shadow_filter").
Value renderer_keys_of(const Value& block) {
    Object o;
    for (const auto& [k, v] : block.as_object()) {
        if (k == "base" || core::owned_tier_key(k)) continue;  // another subsystem's key (audio.convolution) is its owner's
        if (Object mapped; k == "shadows.local" && legacy_local_shadows(v, mapped)) { for (auto& m : mapped) o.push_back(std::move(m)); continue; }
        const RenderFeatureKey* rk = k.find('.') != std::string::npos ? find_render_feature_key(k) : nullptr;
        if (rk != nullptr && rk->key != k && (block.find(rk->key) != nullptr || block.find(rk->setting) != nullptr)) continue;  // the new name wins
        o.emplace_back(rk != nullptr && !rk->setting.empty() ? std::string(rk->setting) : k, v);
    }
    return Value(std::move(o));
}
}  // namespace

namespace {
QualityTier default_tier(const Value& project_settings, const Value* profile_settings, std::string_view profile_name, std::string_view family) {
    if (std::string d = named_tier(project_settings, profile_settings); !d.empty()) return {std::move(d), TierSource::Profile};
    if (family == "mobile") return {"low", TierSource::Family};
    if (profile_name == "low") return {"low", TierSource::ProfileName};
    if (profile_name == "deck") return {"deck", TierSource::ProfileName};
    if (std::string d = named_tier(project_settings, &project_settings); !d.empty()) return {std::move(d), TierSource::Project};
    return {};
}
}  // namespace

bool names_quality_tier(const Value& project_settings, const Value* profile_settings) {
    return !named_tier(project_settings, &project_settings).empty() || !named_tier(project_settings, profile_settings).empty();
}

QualityTier resolve_quality_tier(const Value& project_settings, const Value* profile_settings, std::string_view profile_name, std::string_view family, std::string_view requested) {
    if (!requested.empty() && requested != "auto") {
        const std::vector<std::string> names = quality_tier_names(project_settings, profile_settings);
        const std::string_view name = core::named_choice(names, requested);
        return {std::string(name.empty() ? requested : name), TierSource::Request};
    }
    QualityTier t = default_tier(project_settings, profile_settings, profile_name, family);
    const std::vector<std::string> offered = quality_tier_names(project_settings, profile_settings);
    if (offered.empty() || std::find(offered.begin(), offered.end(), t.name) != offered.end()) return t;
    // a default the profile does not offer: the nearest offered engine tier above it, else below it, else the profile's first
    const auto rank = [](std::string_view n) { for (std::size_t i = 0; i < std::size(kQualityTiers); ++i) if (kQualityTiers[i] == n) return static_cast<int>(i); return -1; };
    const int want = rank(t.name);
    std::string best;
    int best_distance = 1 << 20;
    for (const std::string& o : offered) {
        const int r = rank(o);
        if (r < 0 || want < 0) continue;
        const int distance = r >= want ? (r - want) * 2 : (want - r) * 2 + 1;
        if (distance < best_distance) { best_distance = distance; best = o; }
    }
    t.name = best.empty() ? offered.front() : best;
    return t;
}

std::vector<std::string> quality_tier_names(const Value& project_settings, const Value* profile_settings) {
    std::vector<std::string> out;
    if (const Value* list = member(member(profile_settings, "quality"), "tiers"); list != nullptr && list->type() == core::json::Type::Array) {
        for (const Value& t : list->as_array())
            if (t.type() == core::json::Type::String && known_tier(project_settings, t.as_string()) && std::find(out.begin(), out.end(), t.as_string()) == out.end()) out.push_back(t.as_string());
        if (!out.empty()) return out;
    }
    for (const std::string_view t : kQualityTiers) out.emplace_back(t);
    if (const Value* tiers = member(member(&project_settings, "quality"), "tiers"); tiers != nullptr && tiers->type() == core::json::Type::Object)
        for (const auto& [k, v] : tiers->as_object()) if (v.type() == core::json::Type::Object && !engine_tier(k)) out.push_back(k);
    return out;
}

std::vector<std::string> quality_notes(const Value& project_settings, const Value* profile_settings) {
    std::vector<std::string> out;
    const auto renderer_note = [&](const Value* settings, const char* where) {
        const Value* v = member(member(settings, "renderer"), "local_shadows");
        if (Object mapped; v != nullptr && legacy_local_shadows(*v, mapped)) out.push_back(std::string("renderer: ") + where + " " + legacy_local_shadows_issue(v->as_string(), mapped));
    };
    renderer_note(&project_settings, "project.json's");
    renderer_note(profile_settings, "the profile's");
    const Value* tiers = member(member(&project_settings, "quality"), "tiers");
    if (tiers == nullptr || tiers->type() != core::json::Type::Object) return out;
    for (const auto& [name, block] : tiers->as_object()) {
        const Value* v = block.type() == core::json::Type::Object ? block.find("shadows.local") : nullptr;
        Object mapped;
        if (v == nullptr || !legacy_local_shadows(*v, mapped) || v->as_string() == "fold") continue;
        if (mapped.empty()) out.push_back("quality: tier " + name + " key shadows.local = full is the engine's default, the tier's local_shadow_resolution and local_shadow_atlas; drop shadows.local");
        else out.push_back("quality: tier " + name + " key shadows.local = " + v->as_string() + " is read as " + legacy_local_shadows_text(mapped) + "; write " + kLocalShadowsKeys);
    }
    return out;
}

std::vector<std::string> quality_issues(const Value& project_settings, const Value* profile_settings) {
    std::vector<std::string> out;
    if (const Value* q = member(&project_settings, "quality")) {
        if (q->type() != core::json::Type::Object) out.emplace_back("quality: settings.quality is an object");
        else for (const auto& [k, v] : q->as_object()) {
            if (k == "default") { if (!known_tier(project_settings, string_of(&v))) out.push_back("quality: default names no tier: " + core::json::write_line(v)); }
            else if (k == "tiers") {
                if (v.type() != core::json::Type::Object) { out.emplace_back("quality: tiers is an object of tier blocks"); continue; }
                for (const auto& [name, block] : v.as_object()) {
                    if (block.type() != core::json::Type::Object) { out.push_back("quality: tier " + name + " is not an object"); continue; }
                    if (const Value* base = block.find("base"); base != nullptr &&
                        ((engine_tier(name) && !(name == "deck" && string_of(base) == "low")) || !engine_tier(string_of(base))))
                        out.push_back("quality: tier " + name + " base takes low, deck, medium or high on a project tier; built-in deck may name low");
                    for (const auto& [key, value] : block.as_object()) {
                        if (core::owned_tier_key(key)) continue;  // its owner checks it (audio's tier keys, chapter 30)
                        if (key == "shadows.local") {
                            Object mapped;
                            if (!legacy_local_shadows(value, mapped)) out.push_back("quality: tier " + name + " key shadows.local is no key; set " + kLocalShadowsKeys);
                            else if (value.as_string() == "fold") out.push_back("quality: tier " + name + " key shadows.local = fold reads as local_shadow_atlas 0, under the tier floor of shadows.local_atlas (floor 1024; local_shadow_resolution unchanged)");
                            continue;
                        }
                        const bool dotted = key.find('.') != std::string::npos;
                        const RenderFeatureKey* rk = dotted ? find_render_feature_key(key) : render_feature_key_of_setting(key);
                        const std::string former = former_render_feature_key_issue(key);
                        if (!former.empty()) out.push_back("quality: tier " + name + ": " + former.substr(former.find(' ') + 1));
                        if (dotted && (rk == nullptr || rk->setting.empty())) { if (former.empty()) out.push_back("quality: tier " + name + " key " + key + " is no renderer setting (a tier sets RenderSettings keys)"); }
                        else if (const std::string w = wrong_type(rk != nullptr ? std::string_view(rk->setting) : std::string_view(key), value, key); !w.empty()) out.push_back("quality: tier " + name + " key " + w);
                        else if (const std::string f = under_floor(key, value); !f.empty()) out.push_back("quality: tier " + name + " " + f);
                    }
                }
            } else if (k == "levels") {
                // the project's quality levels; the player reads the current one's vsync and LOD bias
                if (v.type() != core::json::Type::Array) out.emplace_back("quality: levels is the imported list of Unity quality levels");
                else for (std::size_t i = 0; i < v.as_array().size(); ++i) {
                    const Value* ends = member(&v.as_array()[i], "shadow_level_ends");
                    if (ends == nullptr) continue;
                    if (const std::string w = wrong_type("shadow_level_ends", *ends); !w.empty()) out.push_back("quality: level " + std::to_string(i) + " " + w);
                }
            } else if (k == "current") {
                if (!v.is_number()) out.emplace_back("quality: current is the index of an imported Unity quality level");
            } else if (k == "platform_default") {
                if (v.type() != core::json::Type::Object) out.emplace_back("quality: platform_default is an object of imported Unity quality level indices");
            } else out.push_back(std::string(kUnknownMemberIssue) + k + " (tiers, default, and the imported levels, current, platform_default)");
        }
    }
    if (const Value* q = member(profile_settings, "quality")) {
        if (q->type() != core::json::Type::Object) out.emplace_back("quality: the profile's quality is an object");
        else for (const auto& [k, v] : q->as_object()) {
            if (k == "default") {
                const std::string d = string_of(&v);
                const std::vector<std::string> offered = quality_tier_names(project_settings, profile_settings);
                if (d != "auto" && !known_tier(project_settings, d)) out.push_back("quality: the profile's default names no tier: " + core::json::write_line(v));
                else if (d != "auto" && std::find(offered.begin(), offered.end(), d) == offered.end()) out.push_back("quality: the profile's default " + d + " is not in its tiers");
            }
            else if (k == "tiers") {
                if (v.type() != core::json::Type::Array) { out.emplace_back("quality: the profile's tiers is a list of tier names"); continue; }
                for (const Value& t : v.as_array()) if (!known_tier(project_settings, string_of(&t))) out.push_back("quality: the profile's tiers name no tier: " + core::json::write_line(t));
            } else if (k == "keys") {
                if (v.type() != core::json::Type::Object) { out.emplace_back("quality: the profile's keys is an object of tier blocks"); continue; }
                for (const auto& [name, block] : v.as_object()) {
                    if (!known_tier(project_settings, name) || block.type() != core::json::Type::Object) { out.push_back("quality: the profile's keys of " + name + " name no tier or are not an object"); continue; }
                    for (const auto& [key, value] : block.as_object()) {
                        if (core::owned_tier_key(key)) continue;  // its owner checks it (audio's tier keys, chapter 30)
                        if (key == "shadows.local") { out.push_back("quality: the profile's keys of " + name + " key shadows.local is no key; set " + kLocalShadowsKeys); continue; }
                        const RenderFeatureKey* rk = key.find('.') != std::string::npos ? find_render_feature_key(key) : render_feature_key_of_setting(key);
                        if (const std::string former = former_render_feature_key_issue(key); !former.empty()) out.push_back("quality: the profile's keys of " + name + ": " + former.substr(former.find(' ') + 1));
                        if (const std::string w = wrong_type(rk != nullptr ? std::string_view(rk->setting) : std::string_view(key), value, key); !w.empty()) out.push_back("quality: the profile's keys of " + name + " key " + w);
                        else if (const std::string f = under_floor(key, value); !f.empty()) out.push_back("quality: the profile's keys of " + name + " " + f);
                    }
                }
            } else out.push_back(std::string(kUnknownMemberIssue) + k + " of the profile (tiers, default, keys)");
        }
    }
    for (std::string& i : out) while (!i.empty() && (i.back() == '\n' || i.back() == ' ')) i.pop_back();
    return out;
}

const Value* selected_quality_level(const Value& settings) {
    const Value* q = member(&settings, "quality");
    const Value* levels = member(q, "levels");
    if (levels == nullptr || levels->type() != core::json::Type::Array) return nullptr;
    const Value* index = member(member(q, "platform_default"), "Standalone");
    if (index == nullptr || !index->is_number()) index = member(q, "current");
    const auto i = index && index->is_number() ? index->as_int() : 0;
    if (i < 0 || static_cast<std::size_t>(i) >= levels->as_array().size()) return nullptr;
    return &levels->as_array()[static_cast<std::size_t>(i)];
}

std::vector<RendererLayerKeys> renderer_layers(const Value& project_settings, const Value* profile_settings, std::string_view tier) {
    std::vector<RendererLayerKeys> out;
    const Value* block = project_tier_block(project_settings, tier);
    const std::string base = engine_tier(tier) ? std::string(tier) : block != nullptr ? string_of(block->find("base")) : std::string();
    const bool known = engine_tier(base);  // a tier of the project's own without a base says nothing about its reflections
    out.push_back({RendererLayer::Tier, preset_in_force(known ? base : "high", known && names_quality_tier(project_settings, profile_settings))});
    if (const Value* r = member(&project_settings, "renderer"); r != nullptr && r->type() == core::json::Type::Object) out.push_back({RendererLayer::Project, renderer_block_keys(*r)});
    if (const Value* ends = member(selected_quality_level(project_settings), "shadow_level_ends"))
        out.push_back({RendererLayer::Project, Value(Object{{"shadow_level_ends", *ends}})});
    if (block != nullptr) out.push_back({RendererLayer::ProjectTier, renderer_keys_of(*block)});
    if (const Value* r = member(profile_settings, "renderer"); r != nullptr && r->type() == core::json::Type::Object) out.push_back({RendererLayer::Profile, renderer_block_keys(*r)});
    if (const Value* k = member(member(member(profile_settings, "quality"), "keys"), tier); k != nullptr && k->type() == core::json::Type::Object) out.push_back({RendererLayer::ProfileTier, renderer_keys_of(*k)});
    return out;
}

Value renderer_profile_defaults(std::string_view profile) { return preset_in_force(engine_default_tier(profile, {}), false); }

Value renderer_family_defaults(std::string_view family) { return preset_in_force(family == "mobile" ? "low" : "", false); }

Value project_renderer_json(const Value& project_settings, const Value* profile_settings, std::string_view profile_name, std::string_view family, std::string_view tier) {
    Object merged;
    const QualityTier t = resolve_quality_tier(project_settings, profile_settings, profile_name, family, tier);
    for (const RendererLayerKeys& layer : renderer_layers(project_settings, profile_settings, t.name))
        for (const auto& [k, v] : layer.keys.as_object()) {
            bool replaced = false;
            for (auto& [mk, mv] : merged) if (mk == k) { mv = v; replaced = true; }
            if (!replaced) merged.emplace_back(k, v);
        }
    return Value(std::move(merged));
}

std::vector<std::pair<std::string, Value>> tier_defaults_applied(const Value& project_settings, const Value* profile_settings, std::string_view tier) {
    const auto sets = [](const Value* settings, const std::string& key) {
        const Value* r = settings != nullptr && settings->type() == core::json::Type::Object ? settings->find("renderer") : nullptr;
        return r != nullptr && r->type() == core::json::Type::Object && renderer_block_keys(*r).find(key) != nullptr;
    };
    std::vector<std::pair<std::string, Value>> out;
    const Value defaults = preset_in_force(tier, names_quality_tier(project_settings, profile_settings));
    for (const auto& [k, v] : defaults.as_object())
        if (!sets(&project_settings, k) && !sets(profile_settings, k)) out.emplace_back(k, v);
    return out;
}

void apply_renderer_settings(Renderer& renderer, const Value& renderer_json, RenderSettings& settings, std::vector<std::string>& issues) {
    render_settings_from_json(renderer_json, settings, issues);
    renderer.textures().set_mip_limit(settings.texture_mip_limit);  // before the scene binds its textures
    settings.low_forms = renderer.low_forms(settings);  // a low shader profile's forms, for water and weather as for the renderer
    if (settings.low_forms && renderer_json.find("terrain_lod_distance") == nullptr) settings.terrain_lod_distance = kLowTerrainLodDistance;
}

bool apply_renderer_json(Renderer& renderer, const Value& renderer_json, std::string_view project_folder, RenderSettings& settings, std::vector<std::string>& issues) {
    apply_renderer_settings(renderer, renderer_json, settings, issues);
    const Value* list = renderer_json.type() == core::json::Type::Object ? renderer_json.find("features") : nullptr;
    if (list != nullptr && list->type() != core::json::Type::Array) { issues.push_back("renderer: features takes an array of features"); return false; }
    while (!renderer.features().empty()) (void)renderer.remove_feature(renderer.features().front()->name());
    bool ok = true;
    if (list != nullptr) {
        for (const Value& d : list->as_array()) {
            std::string error;
            std::unique_ptr<RendererFeature> f = make_feature(d, project_folder, error);
            if (f == nullptr) { issues.push_back("renderer feature: " + error); ok = false; continue; }
            renderer.add_feature(std::move(f));
        }
    }
    return ok;
}

namespace {
bool stencil_from_graph_options(const shadergraph::MaterialOptions& o) noexcept {
    const MaterialStencil st{
        static_cast<StencilCompare>(o.stencil_compare), o.stencil_ref, o.stencil_read_mask, o.stencil_write_mask,
        static_cast<StencilOp>(o.stencil_pass), static_cast<StencilOp>(o.stencil_fail), static_cast<StencilOp>(o.stencil_depth_fail)
    };
    return pack_stencil_state(st) != 0u;
}
std::atomic<std::uint64_t> g_stencil_scans{0};
std::atomic<std::uint64_t> g_stencil_stops{0};
std::atomic<bool> g_hold_stencil_jobs{false};

// Asked before every file of a scan. A job's scan ends there once stop_stencil_scans ran; a scan a caller waits for goes to its end.
struct ScanStop {
    bool job = false;
    std::uint64_t at = 0;
    [[nodiscard]] bool asked() const noexcept { return job && g_stencil_stops.load(std::memory_order_acquire) != at; }
    [[nodiscard]] bool next_file() const noexcept {
        while (job && g_hold_stencil_jobs.load(std::memory_order_acquire) && !asked()) platform::sleep_ns(1'000'000);
        return !asked();
    }
};

// one material or shader graph file asks for stencil; `graph` names the graph file a graph material reads beside it
bool asset_file_uses_stencil(const std::string& full, const std::string& name, const std::string& assets_root, std::string& graph) {
    graph.clear();
    if (name.ends_with(".shadergraph.json")) {
        std::string text;
        if (!platform::read_text(full, text) || text.find("\"stencil_") == std::string::npos) return false;
        shadergraph::Graph g;
        std::string err;
        if (!shadergraph::load_graph(full, g, err)) return false;
        return stencil_from_graph_options(shadergraph::material_options(g, Value(Object{})));
    }
    std::string text;
    if (!platform::read_text(full, text)) return false;
    if (text.find("\"stencil_") == std::string::npos && text.find("\"graph\"") == std::string::npos) return false;
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) return false;
    if (is_graph_material(v)) {
        const Value* props = v.find("properties");
        const Value empty = Value(Object{});
        shadergraph::Graph g;
        std::string err;
        const Value* ref = v.find("graph");
        if (ref != nullptr && ref->type() == core::json::Type::String && resolve_material_graph_path(assets_root, ref->as_string(), graph, err))
            (void)shadergraph::load_graph(graph, g, err);
        return stencil_from_graph_options(shadergraph::material_options(g, props != nullptr ? *props : empty));
    }
    MaterialAsset ma;
    std::string err;
    return ma.from_json(v, err) && pack_stencil_state(ma.stencil()) != 0u;
}

// a scene's or prefab's JSON file names a SpriteMask, or a sprite's mask interaction other than None
bool scene_file_uses_masks(const std::string& full) {
    std::string text;
    if (!platform::read_text(full, text)) return false;
    return text.find("\"SpriteMask\"") != std::string::npos || text.find("\"VisibleInsideMask\"") != std::string::npos || text.find("\"VisibleOutsideMask\"") != std::string::npos;
}

// the files the scan reads: material and shader graph files under assets/, the JSON files under scenes/ and prefabs/
void stencil_candidates(const platform::ResolvedRoot& project, const std::string& relative, bool assets, std::set<std::string>& visited,
                        std::vector<std::pair<std::string, platform::FileInfo>>& out, const ScanStop& stop) {
    std::string dir, error;
    if (!project.inside(relative, dir, error)) return;
    const std::string resolved = platform::resolved_path(dir);
    if (!resolved.empty() && !visited.insert(resolved).second) return;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    for (platform::FileInfo& e : entries) {
        if (!stop.next_file()) return;
        std::string child = platform::join(relative, e.name);
        if (e.directory) { stencil_candidates(project, child, assets, visited, out, stop); continue; }
        if (assets ? !(e.name.ends_with(".shadergraph.json") || e.name.ends_with(".material.json")) : !e.name.ends_with(".json")) continue;
        std::string checked;
        if (e.link && !project.inside(child, checked, error)) continue;
        out.emplace_back(std::move(child), std::move(e));
    }
}
}  // namespace

std::uint64_t project_stencil_scans() noexcept { return g_stencil_scans.load(std::memory_order_relaxed); }

namespace {
bool settings_stencil(const core::json::Value* project_settings) {
    if (project_settings == nullptr) return false;
    const Value* r = project_settings->find("renderer");
    const Value* st = r != nullptr && r->type() == core::json::Type::Object ? r->find("stencil") : nullptr;
    return st != nullptr && st->type() == core::json::Type::Bool && st->as_bool();
}
// a file's last answer: its size and time, the graph file it read and that one's, and whether it asks for stencil
struct FileAnswer { std::uint64_t size = 0; std::int64_t modified = 0; std::string graph; std::uint64_t graph_size = 0; std::int64_t graph_modified = 0; bool uses = false; };
// a folder's answers per file (as the project's cache holds them), whether scan jobs run for it and whether one of them met a use already
using FileAnswers = std::map<std::string, FileAnswer, std::less<>>;
struct StencilScan { std::shared_ptr<const FileAnswers> files; bool scanned = false, uses = false, running = false, met = false; };
// frames ask under it: held for a few words, never over a file or a map of 100,000 answers
std::mutex& stencil_mutex() { static std::mutex m; return m; }
std::mutex& answers_file_mutex() { static std::mutex m; return m; }
std::atomic<std::uint64_t> g_stencil_reads{0};
std::map<std::string, StencilScan, std::less<>>& stencil_scans() { static std::map<std::string, StencilScan, std::less<>> m; return m; }

std::string stencil_cache_file(const std::string& folder) { return platform::join(platform::join(folder, "cache"), "stencil-scan.json"); }

FileAnswers load_answers(const std::string& folder) {
    FileAnswers out;
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(stencil_cache_file(folder), text) || !core::json::parse(text, v, perr)) return out;
    const Value* files = v.find("files");
    if (files == nullptr || files->type() != core::json::Type::Object) return out;
    for (const auto& [path, f] : files->as_object()) {
        if (f.type() != core::json::Type::Object) continue;
        FileAnswer a;
        const auto num = [&](const char* k) { const Value* x = f.find(k); return x != nullptr && x->type() == core::json::Type::Int ? x->as_int() : std::int64_t{-1}; };
        a.size = static_cast<std::uint64_t>(num("size"));
        a.modified = num("modified");
        a.graph_size = static_cast<std::uint64_t>(num("graph_size"));
        a.graph_modified = num("graph_modified");
        if (const Value* g = f.find("graph"); g != nullptr && g->type() == core::json::Type::String) a.graph = g->as_string();
        const Value* u = f.find("uses");
        a.uses = u != nullptr && u->type() == core::json::Type::Bool && u->as_bool();
        out.emplace(path, std::move(a));
    }
    return out;
}

void save_answers(const std::string& folder, const FileAnswers& answers, const ScanStop& stop) {
    Object files;
    for (const auto& [path, a] : answers) {
        Object f{{"size", Value(static_cast<std::int64_t>(a.size))}, {"modified", Value(a.modified)}, {"uses", Value(a.uses)}};
        if (!a.graph.empty()) { f.emplace_back("graph", Value(a.graph)); f.emplace_back("graph_size", Value(static_cast<std::int64_t>(a.graph_size))); f.emplace_back("graph_modified", Value(a.graph_modified)); }
        files.emplace_back(path, Value(std::move(f)));
    }
    const std::string dir = platform::join(folder, "cache"), text = core::json::write(Value(Object{{"files", Value(std::move(files))}}));
    const std::lock_guard lock(answers_file_mutex());
    if (!stop.asked() && (platform::is_directory(dir) || platform::create_directories(dir))) (void)platform::write_text(stencil_cache_file(folder), text);
}
// One scan of a project's folder: its files and their answers, those not kept to be read by any thread.
struct StencilRead {
    explicit StencilRead(std::string project_folder, const ScanStop& stops) : folder(std::move(project_folder)), project(folder), stop(stops) {}
    const std::string folder;
    const platform::ResolvedRoot project;
    const ScanStop stop;
    std::vector<std::pair<std::string, platform::FileInfo>> candidates;
    std::size_t assets_end = 0, known_files = 0;
    std::vector<FileAnswer> answers;   // one a candidate
    std::vector<std::size_t> unread;   // the candidates without a kept answer
    std::optional<platform::CountedSteps> steps;
    std::atomic<std::size_t> next{0};  // the scan jobs take `unread` from here
    std::atomic<unsigned> lanes{0};
    std::atomic<bool> met{false};
};

// The first use a scan job meets answers project_uses_stencil_async before the rest is read.
void meet_stencil(StencilRead& s) {
    if (!s.stop.job || s.met.exchange(true)) return;
    const std::lock_guard lock(stencil_mutex());
    stencil_scans()[s.folder].met = true;
}

// Lists the files and takes the kept answers: a file whose size and time (and its graph's) are as last time is not read again.
void list_stencil_files(StencilRead& s) {
    std::set<std::string> visited;
    platform::progress_step("list the files the stencil scan reads");
    stencil_candidates(s.project, "assets", true, visited, s.candidates, s.stop);
    s.assets_end = s.candidates.size();
    visited.clear();
    stencil_candidates(s.project, "scenes", false, visited, s.candidates, s.stop);
    stencil_candidates(s.project, "prefabs", false, visited, s.candidates, s.stop);
    std::shared_ptr<const FileAnswers> files;
    {
        const std::lock_guard lock(stencil_mutex());
        files = stencil_scans()[s.folder].files;
    }
    if (files == nullptr) files = std::make_shared<const FileAnswers>(load_answers(s.folder));
    s.known_files = files->size();
    s.answers.resize(s.candidates.size());
    for (std::size_t i = 0; i < s.candidates.size() && !s.stop.asked(); ++i) {
        const auto& [rel, info] = s.candidates[i];
        const auto it = files->find(rel);
        bool keep = it != files->end() && it->second.size == info.size && it->second.modified == info.modified_ns;
        if (keep && !it->second.graph.empty()) {
            platform::FileInfo g;
            std::string checked, error;
            keep = it->second.graph.starts_with("assets/") && s.project.inside(it->second.graph, checked, error);
            if (keep) keep = platform::stat(checked, g) ? g.size == it->second.graph_size && g.modified_ns == it->second.graph_modified : it->second.graph_size == 0 && it->second.graph_modified == 0;
        }
        if (!keep) { s.unread.push_back(i); continue; }
        s.answers[i] = it->second;
        if (s.answers[i].uses) meet_stencil(s);
    }
    s.steps.emplace("read the files the stencil scan needs", s.unread.size());
}

void read_stencil_files(StencilRead& s, std::size_t begin, std::size_t end) {
    const std::string assets_root = platform::join(s.folder, "assets");
    for (std::size_t k = begin; k < end && s.stop.next_file(); ++k) {
        const std::size_t i = s.unread[k];
        const auto& [rel, info] = s.candidates[i];
        FileAnswer& a = s.answers[i];
        a.size = info.size;
        a.modified = info.modified_ns;
        const std::string full = platform::join(s.folder, rel);
        a.uses = i < s.assets_end ? asset_file_uses_stencil(full, info.name, assets_root, a.graph) : scene_file_uses_masks(full);
        if (platform::FileInfo g; !a.graph.empty() && platform::stat(a.graph, g)) { a.graph_size = g.size; a.graph_modified = g.modified_ns; }
        if (a.uses) meet_stencil(s);
        s.steps->one_done();
    }
}

// Keeps what was read and answers for the files `left_out` does not name. A scan that was stopped keeps nothing and says false.
bool keep_stencil_answers(StencilRead& s, const scene::LeftOutFiles& left_out) {
    if (s.stop.asked()) return false;
    // a graph by its path below the project: the answers hold in a copy or a moved folder too
    for (const std::size_t i : s.unread) {
        std::string relative, error;
        if (!s.answers[i].graph.empty() && s.project.relative_of(s.answers[i].graph, relative, error)) s.answers[i].graph = std::move(relative);
    }
    bool uses = false, any = false;
    const auto now = std::make_shared<FileAnswers>();
    for (std::size_t i = 0; i < s.candidates.size(); ++i) {
        const std::string& rel = s.candidates[i].first;
        any = any || s.answers[i].uses;
        uses = uses || (s.answers[i].uses && (left_out.empty() || !left_out.has(rel)));
        now->emplace(rel, std::move(s.answers[i]));
    }
    if (!s.unread.empty()) { g_stencil_scans.fetch_add(1, std::memory_order_relaxed); g_stencil_reads.fetch_add(s.unread.size(), std::memory_order_relaxed); }
    std::shared_ptr<const FileAnswers> former;  // freed after the lock
    {
        const std::lock_guard lock(stencil_mutex());
        StencilScan& known = stencil_scans()[s.folder];
        former = std::exchange(known.files, now);
        known.uses = any;
        known.scanned = true;
    }
    if (!s.unread.empty() || s.known_files != s.candidates.size()) save_answers(s.folder, *now, s.stop);
    return uses;
}

// For a caller that waits: the files are read beside each other. A world of small files is 100,000 of them.
bool scan_project_for_stencil(const std::string& folder, const scene::LeftOutFiles& left_out) {
    StencilRead s(folder, ScanStop{});
    list_stencil_files(s);
    if (!jobs::started() || s.unread.size() < 2) {
        read_stencil_files(s, 0, s.unread.size());
    } else {
        const core::LoadWait wait("the stencil scan of the project's files");
        jobs::Counter done;
        jobs::parallel_for({.name = "renderer.stencil-scan", .subsystem = "renderer", .count = s.unread.size(), .batch = 16,
                            .fn = [&s](std::size_t begin, std::size_t end) { read_stencil_files(s, begin, end); }, .signal = &done});
        jobs::wait(done);
    }
    return keep_stencil_answers(s, left_out);
}

// Background jobs that wait for none: half the workers read, each a few files at a time, so other background work has its turn.
void run_stencil_job(std::function<void()> fn) {
    jobs::JobDesc job;
    job.name = "renderer.stencil-scan";
    job.subsystem = "renderer";
    job.top_level = true;
    job.background = true;
    job.fn = std::move(fn);
    jobs::run(std::move(job));
}
void end_stencil_jobs(StencilRead& s) {
    (void)keep_stencil_answers(s, {});
    const std::lock_guard lock(stencil_mutex());
    stencil_scans()[s.folder].running = false;
}
void stencil_lane(const std::shared_ptr<StencilRead>& s) {
    constexpr std::size_t kTurn = 32;
    const std::size_t begin = s->next.fetch_add(kTurn, std::memory_order_relaxed);
    if (begin < s->unread.size() && !s->stop.asked()) {
        read_stencil_files(*s, begin, std::min(begin + kTurn, s->unread.size()));
        run_stencil_job([s] { stencil_lane(s); });
    } else if (s->lanes.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        end_stencil_jobs(*s);
    }
}
void start_stencil_jobs(const std::string& folder) {
    const auto s = std::make_shared<StencilRead>(folder, ScanStop{true, g_stencil_stops.load(std::memory_order_acquire)});
    run_stencil_job([s] {
        list_stencil_files(*s);
        const unsigned lanes = std::max(1u, (jobs::worker_count() - 1) / 2);
        s->lanes.store(lanes, std::memory_order_release);
        for (unsigned k = 0; k < lanes; ++k) run_stencil_job([s] { stencil_lane(s); });
    });
}
}  // namespace

std::uint64_t project_stencil_reads() noexcept { return g_stencil_reads.load(std::memory_order_relaxed); }

bool project_uses_stencil(std::string_view project_folder, const core::json::Value* project_settings) { return project_uses_stencil(project_folder, project_settings, scene::LeftOutFiles{}); }

bool project_uses_stencil(std::string_view project_folder, const core::json::Value* project_settings, const scene::LeftOutFiles& left_out) {
    if (settings_stencil(project_settings)) return true;
    return !project_folder.empty() && scan_project_for_stencil(std::string(project_folder), left_out);
}

void forget_project_stencil_scans() noexcept {
    const std::lock_guard lock(stencil_mutex());
    stencil_scans().clear();
}

void stop_stencil_scans() noexcept {
    g_stencil_stops.fetch_add(1, std::memory_order_acq_rel);
    const std::lock_guard lock(answers_file_mutex());  // an answers file under way is whole, and none is written after this
}
void hold_stencil_jobs(bool on) noexcept { g_hold_stencil_jobs.store(on, std::memory_order_release); }

std::optional<bool> project_uses_stencil_async(std::string_view project_folder, const core::json::Value* project_settings, bool anew) {
    if (settings_stencil(project_settings)) return true;
    if (project_folder.empty()) return false;
    const std::string folder(project_folder);
    {
        const std::lock_guard lock(stencil_mutex());
        StencilScan& known = stencil_scans()[folder];
        if (anew) known.scanned = false;
        if (known.scanned) return known.uses;
        if (known.running) return known.met ? std::optional<bool>(true) : std::nullopt;
        known.running = true;
        known.met = false;
    }
    if (jobs::worker_count() <= 1) {  // no thread takes a background job
        const bool uses = project_uses_stencil(folder, nullptr);
        const std::lock_guard lock(stencil_mutex());
        stencil_scans()[folder].running = false;
        return uses;
    }
    start_stencil_jobs(folder);
    return std::nullopt;
}

bool document_uses_sprite_masks(const scene::Document& doc) {
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        if (e->components.contains("SpriteMask")) return true;
        const auto it = e->components.find("SpriteRenderer");
        if (it == e->components.end()) continue;
        const Value* m = it->second.find("mask_interaction");
        if (m != nullptr && m->type() == core::json::Type::String && m->as_string() != "None") return true;
    }
    return false;
}

bool parse_water_weather_tier(std::string_view name, WaterWeatherTier& out) noexcept {
    if (name == "auto") out = WaterWeatherTier::Auto;
    else if (name == "low") out = WaterWeatherTier::Low;
    else if (name == "medium") out = WaterWeatherTier::Medium;
    else if (name == "high") out = WaterWeatherTier::High;
    else return false;
    return true;
}

std::array<std::uint32_t, 2> render_scale_size(const RenderSettings& s, std::uint32_t width, std::uint32_t height) noexcept {
    if (s.upscaler == UpscalerBackend::Xess && s.render_scale == upscaler_scale(UpscalerBackend::Xess, s.upscaler_mode))
        return {upscaler_render_side(width, s.upscaler, s.upscaler_mode), upscaler_render_side(height, s.upscaler, s.upscaler_mode)};
    const float k = std::clamp(s.render_scale, s.upscaler != UpscalerBackend::None ? kUpscalerScaleMin : kRenderScaleMin, 1.0f);
    if (k >= 1.0f) return {width, height};
    const auto side = [k](std::uint32_t v) { return std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(v) * static_cast<double>(k)))); };
    return {side(width), side(height)};
}

float mip_bias_of(const RenderSettings& s, bool temporal, UpscalerBackend upscaler) noexcept {
    if (s.mip_bias != kMipBiasAuto) return std::clamp(s.mip_bias, kMipBiasMin, 0.0f);
    const std::uint32_t display = s.display_width != 0 ? s.display_width : s.width;
    if (upscaler != UpscalerBackend::None) return upscaler_mip_bias(upscaler, s.width, display);
    const double ratio = s.width == 0 ? 1.0 : std::min(1.0, static_cast<double>(s.width) / static_cast<double>(display));
    return std::max(kMipBiasMin, static_cast<float>(std::log2(ratio)) + (temporal ? kTemporalMipBias : 0.0f));
}

std::string_view water_weather_tier_name(WaterWeatherTier tier) noexcept {
    switch (tier) {
        case WaterWeatherTier::Low: return "low";
        case WaterWeatherTier::Medium: return "medium";
        case WaterWeatherTier::High: return "high";
        case WaterWeatherTier::Auto: break;
    }
    return "auto";
}

bool parse_water_surface_detail(std::string_view name, WaterSurfaceDetail& out) noexcept {
    if (name == "auto") out = WaterSurfaceDetail::Auto;
    else if (name == "low") out = WaterSurfaceDetail::Low;
    else if (name == "full") out = WaterSurfaceDetail::Full;
    else return false;
    return true;
}

std::string_view water_surface_detail_name(WaterSurfaceDetail detail) noexcept {
    switch (detail) {
        case WaterSurfaceDetail::Low: return "low";
        case WaterSurfaceDetail::Full: return "full";
        case WaterSurfaceDetail::Auto: break;
    }
    return "auto";
}

bool parse_fog_lights_mode(std::string_view name, FogLightsMode& out) noexcept {
    if (name == "auto") out = FogLightsMode::Auto;
    else if (name == "off") out = FogLightsMode::Off;
    else if (name == "on") out = FogLightsMode::On;
    else return false;
    return true;
}

std::string_view fog_lights_mode_name(FogLightsMode mode) noexcept {
    switch (mode) {
        case FogLightsMode::Off: return "off";
        case FogLightsMode::On: return "on";
        case FogLightsMode::Auto: break;
    }
    return "auto";
}

bool parse_terrain_sample(std::string_view name, TerrainSample& out) noexcept {
    if (name == "off") out = TerrainSample::Off;
    else if (name == "colour") out = TerrainSample::Colour;
    else if (name == "full") out = TerrainSample::Full;
    else return false;
    return true;
}

std::string_view terrain_sample_name(TerrainSample mode) noexcept {
    switch (mode) {
        case TerrainSample::Off: return "off";
        case TerrainSample::Colour: return "colour";
        case TerrainSample::Full: break;
    }
    return "full";
}

WaterSurfaceDetail resolve_water_surface_detail(WaterWeatherTier tier, const RenderSettings& s) noexcept {
    if (s.water_surface_detail != WaterSurfaceDetail::Auto) return s.water_surface_detail;
    return tier == WaterWeatherTier::Low ? WaterSurfaceDetail::Low : WaterSurfaceDetail::Full;
}

WaterWeatherTier resolve_water_weather_tier(WaterWeatherTier component, const RenderSettings& s) {
    if (component != WaterWeatherTier::Auto) return component;
    if (s.water_weather_tier != WaterWeatherTier::Auto) return s.water_weather_tier;
    return s.low_forms ? WaterWeatherTier::Low : WaterWeatherTier::High;
}

namespace {
constexpr std::string_view kProjectQualityMembers[] = {"default", "tiers", "levels", "current", "platform_default"};
constexpr std::string_view kProfileQualityMembers[] = {"default", "tiers", "keys"};

void unknown_renderer_members(const Value& section, bool, std::vector<core::UnknownMember>& out) {
    RenderSettings scratch;
    std::vector<std::string> issues;
    render_settings_from_json(section, scratch, issues);
    const Value written = render_settings_to_json(RenderSettings{});
    std::vector<std::string_view> names{"features"};
    for (const auto& [name, value] : written.as_object()) names.push_back(name);
    for (const std::string& i : issues)
        if (i.starts_with(kUnknownKeyIssue)) {
            const std::string key = i.substr(kUnknownKeyIssue.size());
            out.push_back({key, core::nearest_name(key, names)});
        }
}

void unknown_quality_members(const Value& section, bool profile, std::vector<core::UnknownMember>& out) {
    const Value holder(Object{{"quality", section}});
    const std::vector<std::string> issues = profile ? quality_issues(Value(Object{}), &holder) : quality_issues(holder, nullptr);
    const std::span<const std::string_view> known = profile ? std::span<const std::string_view>(kProfileQualityMembers) : std::span<const std::string_view>(kProjectQualityMembers);
    for (const std::string& i : issues)
        if (i.starts_with(kUnknownMemberIssue)) {
            const std::string key = i.substr(kUnknownMemberIssue.size(), i.find(' ', kUnknownMemberIssue.size()) - kUnknownMemberIssue.size());
            out.push_back({key, core::nearest_name(key, known)});
        }
}
JAGE_SETTINGS_SECTION_OF_READER("renderer", &unknown_renderer_members);
JAGE_SETTINGS_SECTION_OF_READER("quality", &unknown_quality_members);
}  // namespace

}  // namespace jage::renderer
