// source: w3c2026, own, manual 15 "Quality matrix"
#include "quality_matrix.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/perceptual.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Shot {
    std::vector<float> pixels;
    std::string sha256;
    std::vector<double> gpu_ms, gpu_frame_ms, cpu_ms;
    std::map<std::string, std::vector<double>> pass_us;
    std::vector<double> sun_shadow_us;  // per timed frame the suns' passes (shadows), 0 in a frame that drew none
    std::vector<std::string> rooms;  // closed rooms without a reflection probe in the scene's world
    std::uint64_t footprint = 0;
    std::uint32_t shadow_atlas = 0;  // the shadow atlas texture's side in the still
    std::uint64_t texture_bytes = 0;  // TextureStore::image_bytes after the still
    Value settings;  // render_settings_to_json of what the variant drew with
};

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const auto i = jage::core::saturate_cast<std::size_t>(std::floor(p * static_cast<double>(v.size() - 1) + 0.5));
    return v[std::min(i, v.size() - 1)];
}

Value off_value(std::string_view off) {
    Value v;
    core::json::ParseError e;
    if (core::json::parse(off, v, e) && v.type() != core::json::Type::Object && v.type() != core::json::Type::Array) return v;
    return Value(std::string(off));
}

std::string text_of(const Value& v) {
    if (v.type() == core::json::Type::String) return v.as_string();
    std::string s = core::json::write_line(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

bool has_features(const Value& renderer) {
    const Value* f = renderer.find("features");
    return f != nullptr && f->type() == core::json::Type::Array;
}

bool listed(std::string_view list, std::string_view key) {
    std::size_t start = 0;
    while (start <= list.size()) {
        const std::size_t c = list.find(',', start);
        if (list.substr(start, c == std::string_view::npos ? std::string_view::npos : c - start) == key) return true;
        if (c == std::string_view::npos) break;
        start = c + 1;
    }
    return false;
}

}  // namespace

core::json::Value quality_variant_json(const QualityScene& scene, const core::json::Value& renderer_json) {
    Object o;
    const Value defaults = render_settings_to_json(RenderSettings{});
    for (const auto& [k, v] : defaults.as_object()) if (k != "features" && !listed(scene.own_keys, k)) o.emplace_back(k, v);
    Value out(std::move(o));
    if (renderer_json.type() == core::json::Type::Object) for (const auto& [k, v] : renderer_json.as_object()) out.set(k, v);
    if (out.find("features") == nullptr && !scene.features.empty()) {
        Value f;
        core::json::ParseError e;
        if (core::json::parse(scene.features, f, e)) out.set("features", std::move(f));
    }
    return out;
}

RenderSettings quality_visit_settings(Renderer& renderer, const core::json::Value& variant, std::string_view folder, const RenderSettings& base,
                                      std::uint32_t width, std::uint32_t height, bool environment_amortised, std::vector<std::string>& issues) {
    RenderSettings s = base;
    if (has_features(variant)) (void)apply_renderer_json(renderer, variant, folder, s, issues);
    else render_settings_from_json(variant, s, issues);
    s.width = width;
    s.height = height;
    s.environment_amortised = environment_amortised;
    return s;
}

RenderSettings quality_change_start_settings(Renderer& renderer, const core::json::Value& variant, std::string_view folder, const RenderSettings& base,
                                            std::uint32_t width, std::uint32_t height, std::vector<std::string>& issues) {
    RenderSettings s = quality_visit_settings(renderer, variant, folder, base, width, height, true, issues);
    s.low_forms = renderer.low_forms(s);
    return s;
}

bool keep_undefined_light(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::vector<float>& still, std::string& error) {
    if (settings.msaa <= 1) return true;
    RenderSettings s = settings;
    s.msaa = 1;
    std::vector<float> one;
    if (!renderer.render_to_float(world, s, one, error)) return false;
    if (one.size() != still.size()) { error = "the frame at one sample a pixel has another size"; return false; }
    for (std::size_t i = 0; i < one.size(); ++i) if (!std::isfinite(one[i])) still[i] = one[i];
    return true;
}

namespace {

std::string fixed(double v, int digits) {
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", digits, v);
    return b;
}

// Frame spans and pass timestamps can arrive on different executions.
bool measure(r::Device& dev, Renderer& rnd, ecs::World& w, const RenderSettings& s, std::uint32_t frames, Shot& out, std::string& error) {
    if (frames == 0) return true;
    r::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "quality-matrix-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    graph.set_frame_timer(true);
    constexpr std::uint32_t kSettle = 4;
    bool ok = true;
    for (std::uint32_t f = 0; f < frames + kSettle && ok; ++f) {
        const std::int64_t t0 = platform::monotonic_ns();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "quality-matrix-target");
        rnd.render(w, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; break; }
        graph.execute();
        dev.end_frame();
        const std::int64_t t1 = platform::monotonic_ns();
        if (f < kSettle) continue;
        out.cpu_ms.push_back(static_cast<double>(t1 - t0) / 1e6);
        const std::uint64_t span = graph.frame_data().gpu_frame_ns;
        if (graph.frame_data().gpu_frame >= kSettle && span != 0) out.gpu_frame_ms.push_back(static_cast<double>(span) / 1e6);
        if (graph.frame_data().timed.empty() || graph.frame_data().timed_frame < kSettle) continue;
        std::uint64_t all = 0, sun = 0;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            if (p.gpu_ns == 0) continue;
            all += p.gpu_ns;
            if (p.name == "shadows") sun += p.gpu_ns;
            out.pass_us[p.name].push_back(static_cast<double>(p.gpu_ns) / 1e3);
        }
        if (all != 0) { out.gpu_ms.push_back(static_cast<double>(all) / 1e6); out.sun_shadow_us.push_back(static_cast<double>(sun) / 1e3); }
    }
    dev.wait_idle();
    for (const auto& t : graph.drain_frame_times())
        if (t.frame >= kSettle) out.gpu_frame_ms.push_back(static_cast<double>(t.ns) / 1e6);
    graph.release();
    dev.destroy(target);
    return ok;
}

struct Options {
    std::vector<std::string> scenes, profiles, tiers, keys;
    std::uint32_t width = 1920, height = 1080, frames = 120;
    std::string out, project, stills;
    bool calibrate = false, require_pass = false;
    std::map<std::string, std::string> states;  // --keys key=state: the state under test instead of the key's off-state
    std::function<void(Renderer&)> on_still;     // after the still, before the timed frames (jage shadow)
};

// One variant: a fresh renderer and world, the still once the features' histories converged, then the timed frames.
bool render_variant(r::Device& dev, const QualityScene& qs, const Options& o, const Value& renderer_json, const RenderFeatureKey* component, Shot& out, bool& absent,
                    std::string& error) {
    Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    bool visited = false;
    absent = false;
    const Value json = quality_variant_json(qs, renderer_json);
    RenderSettings tier;
    std::vector<std::string> issues;
    render_settings_from_json(json, tier, issues);
    if (!issues.empty()) { error = issues.front(); return false; }
    const QualitySceneVisit visit = [&](ecs::World& w, const RenderSettings& base) -> bool {
        RenderSettings s = quality_visit_settings(rnd, json, o.project, base, o.width, o.height, false, issues);
        if (!issues.empty()) { error = issues.front(); return false; }
        if (component != nullptr && !component->set_off(w, s)) { absent = true; visited = true; return true; }
        out.settings = render_settings_to_json(s);
        // the first frame's sky sees no camera yet, and a feature names its frames once it drew: still_frames after the first
        if (!rnd.render_to_float(w, s, out.pixels, error)) return false;
        for (std::uint32_t f = 1; f < std::max(2u, rnd.still_frames()); ++f) if (!rnd.render_to_float(w, s, out.pixels, error)) return false;
        out.shadow_atlas = rnd.stats().shadow_atlas;
        out.texture_bytes = rnd.textures().image_bytes();
        if (o.on_still) o.on_still(rnd);
        if (component == nullptr)
            for (const ProbelessRoom& room : probe_less_rooms(rnd, w)) out.rooms.push_back(room.what + " (" + fixed(static_cast<double>(room.at.x), 2) + ", " + fixed(static_cast<double>(room.at.y), 2) + ", " + fixed(static_cast<double>(room.at.z), 2) + ")");
        if (!measure(dev, rnd, w, s, o.frames, out, error)) return false;
        out.footprint = platform::resident_bytes();
        if (!keep_undefined_light(rnd, w, s, out.pixels, error)) return false;  // last: its programs and targets are not the variant's
        visited = true;
        return true;
    };
    rnd.textures().set_mip_limit(tier.texture_mip_limit);  // the scene binds its textures under the variant's limit
    if (!qs.run(rnd, tier, visit, error)) return false;
    if (!visited) { error = "the scene " + std::string(qs.name) + " rendered nothing"; return false; }
    if (absent) return true;
    std::vector<std::uint8_t> bytes(out.pixels.size() * sizeof(float));
    if (!bytes.empty()) std::memcpy(bytes.data(), out.pixels.data(), bytes.size());
    out.sha256 = core::sha256(bytes).hex();
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

std::vector<std::uint8_t> to_srgb8(std::span<const float> p) {
    std::vector<std::uint8_t> out(p.size());
    for (std::size_t i = 0; i < p.size(); ++i) {
        float v = std::isfinite(p[i]) ? p[i] : 0.0f;
        if ((i & 3) != 3) { v = std::clamp(v, 0.0f, 1.0f); v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; } else v = 1.0f;
        out[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return out;
}

// A cell of the contact sheet: the sRGB image box-filtered to cell_w x cell_h.
void blit_cell(std::span<const std::uint8_t> srgb, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t>& sheet, std::uint32_t sheet_w, std::uint32_t cx, std::uint32_t cy,
               std::uint32_t cell_w, std::uint32_t cell_h) {
    for (std::uint32_t y = 0; y < cell_h; ++y)
        for (std::uint32_t x = 0; x < cell_w; ++x) {
            const std::uint32_t x0 = x * w / cell_w, x1 = std::max(x0 + 1, (x + 1) * w / cell_w), y0 = y * h / cell_h, y1 = std::max(y0 + 1, (y + 1) * h / cell_h);
            std::uint32_t acc[3] = {0, 0, 0};
            for (std::uint32_t yy = y0; yy < y1; ++yy)
                for (std::uint32_t xx = x0; xx < x1; ++xx)
                    for (std::size_t k = 0; k < 3; ++k) acc[k] += srgb[(static_cast<std::size_t>(yy) * w + xx) * 4 + k];
            const std::uint32_t n = (x1 - x0) * (y1 - y0);
            std::uint8_t* d = sheet.data() + (static_cast<std::size_t>(cy + y) * sheet_w + cx + x) * 4;
            for (std::size_t k = 0; k < 3; ++k) d[k] = static_cast<std::uint8_t>((acc[k] + n / 2) / n);
            d[3] = 255;
        }
}

std::vector<std::string> split_list(std::string_view s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t c = s.find(',', start);
        const std::string_view part = s.substr(start, c == std::string_view::npos ? std::string_view::npos : c - start);
        if (!part.empty()) out.emplace_back(part);
        if (c == std::string_view::npos) break;
        start = c + 1;
    }
    return out;
}

// The variant a key's off-state makes of the full renderer object; false when the matrix cannot switch it in this scene.
bool off_json(const RenderFeatureKey& k, std::string_view off, bool requested, const Value& full_json, const Value& full_settings, Value& out, std::string& state) {
    if (off.empty()) return false;
    if (k.status == OffStatus::NotApplicable && (!requested || k.sw != SwitchKind::Settings)) return false;
    if (k.sw == SwitchKind::Settings) {
        const Value* now = full_settings.find(k.setting);
        if (now == nullptr || text_of(*now) == off) return false;
        state = text_of(*now);
        out = full_json;
        if (out.type() != core::json::Type::Object) out = Value(Object{});
        out.set(k.setting, off_value(off));
        return true;
    }
    if (k.sw != SwitchKind::FeatureList || k.feature_type.empty() || !has_features(full_json)) return false;
    const Value* drawn = listed_feature(full_json, k.feature_type);
    if (drawn == nullptr || !feature_entry_active(*drawn)) return false;
    state = "present";
    if (!k.feature_setting.empty()) {
        const Value* settings = drawn->find("settings");
        const Value* now = settings != nullptr ? settings->find(k.feature_setting) : nullptr;
        state = now != nullptr ? text_of(*now) : "Automatic";
        if (state == off) return false;
    }
    out = full_json;
    Array& list = out.find("features")->as_array();
    if (k.feature_setting.empty()) { std::erase_if(list, [&](const Value& f) { return is_feature_entry(f, k.feature_type); }); return true; }
    for (Value& f : list) {
        if (!is_feature_entry(f, k.feature_type)) continue;
        Value* settings = f.find("settings");
        if (settings == nullptr) settings = &f.set("settings", Value(Object{}));
        settings->set(k.feature_setting, Value(std::string(off)));
    }
    return true;
}

struct Row {
    std::string scene, profile, key, state, off, sha256;
    bool absent = false;
    CoherenceCheck check;
    PerceptualDifference perceptual;
    double gpu_median = 0, gpu_p95 = 0, cpu_median = 0, footprint_mib = 0;
};

struct Calibration {
    std::string_view scene, key, full;
    bool expect_pass;
    std::string_view tier = {};  // the tier's renderer object under `full`; empty: the engine defaults
    std::string_view state = {};  // the state under test; empty: the key's off-state (a state under the floor shows why the floor holds)
};
// The known-good off-states must pass, the known-bad ones must fail.
constexpr Calibration kCalibration[] = {
    {"weather-stage", "weather.clouds", "{}", true},
    {"open-sea", "water.ocean_tier", "{}", true},
    {"test-scene", "ao.ssao", R"({"features": [{"type": "ScreenSpaceAmbientOcclusion"}]})", true},
    {"hdr-scene", "aa.method", R"({"aa_method": "fxaa"})", true},
    {"impostors", "impostors.enabled", "{}", true},
    {"hlod", "hlod.enabled", "{}", true},
    {"test-scene", "lights.additional", R"({"light_fold": false})", false, {}, "disabled"},
    {"test-scene", "lights.additional", "{}", true, {}, "disabled"},
    {"test-scene", "lights.cluster_cap", R"({"max_lights_per_cluster": 64})", true, "low", {}},
    {"lamp-room", "lights.cluster_cap", R"({"max_lights_per_cluster": 64})", true, "low", {}},
    {"lamp-room-dense", "lights.cluster_cap", R"({"max_lights_per_cluster": 64})", true, "low", {}},
    {"lamp-room-dense", "lights.cluster_cap", R"({"max_lights_per_cluster": 64, "light_fold": false})", false, "low"},
    {"hdr-scene", "post.effects", "{}", true, {}, {}},
    {"hdr-scene", "post.enabled", "{}", false},
    {"lamp-room", "shadows.enabled", "{}", false},
    {"test-scene", "culling.frustum", "{}", true},
    {"lamp-room", "shadows.sun", "{}", true},
    {"lamp-room-dense", "shadows.local_resolution", "{}", true},
    {"lamp-room-dense", "shadows.local_atlas", "{}", true},
    {"lamp-room-dense", "shadows.local_atlas", "{}", false, {}, "0"},
    {"lamp-room", "shadows.atlas", "{}", true},
    {"lamp-room", "shadows.atlas", "{}", true, {}, "1024"},
    {"probe-room", "reflections.max_probes", "{}", true},
    {"probe-room", "reflections.max_probes", "{}", false, {}, "0"},
    {"lamp-room", "lights.additional", "{}", false, {}, "disabled"},
    {"lamp-room", "lights.additional", "{}", false, {}, "per_vertex"},
    {"hlod", "shadows.levels", "{}", true, {}, "1"},
    {"test-scene", "ao.form", R"({"features": [{"type": "ScreenSpaceAmbientOcclusion"}]})", true},
    {"skin-head", "skin.scatter", "{}", true},
    // no-GI hemisphere look (scene_clipmap high): lamps that go out without a fold leave lit tiles dark, a sun without shadows lights shaded ones
    {"hdr-scene", "lights.additional", R"({"scene_clipmap": "high", "light_fold": false})", false, {}, "disabled"},
    {"hlod", "shadows.enabled", R"({"scene_clipmap": "high"})", false},
};

Value row_json(const Row& r, bool with_expectation, bool expected) {
    Object o;
    o.emplace_back("scene", Value(r.scene));
    o.emplace_back("profile", Value(r.profile));
    o.emplace_back("key", Value(r.key));
    o.emplace_back("state", Value(r.state));
    o.emplace_back("off", Value(r.off));
    o.emplace_back("verdict", Value(r.key.empty() ? "full" : r.check.pass ? "pass" : "fail"));
    if (with_expectation) o.emplace_back("expected", Value(expected ? "pass" : "fail"));
    o.emplace_back("sha256", Value(r.sha256));
    if (!r.key.empty()) {
        o.emplace_back("mean_ratio", Value(fixed(r.check.mean_ratio, 4)));
        o.emplace_back("black_rise_pp", Value(fixed(r.check.black_rise_pp, 3)));
        o.emplace_back("clip_rise_pp", Value(fixed(r.check.clip_rise_pp, 3)));
        o.emplace_back("lit_tiles", Value(static_cast<std::int64_t>(r.check.lit_tiles)));
        o.emplace_back("missing_tiles", Value(static_cast<std::int64_t>(r.check.missing_tiles)));
        o.emplace_back("worst_kept", Value(fixed(r.check.worst_kept, 4)));
        o.emplace_back("dark_tiles", Value(static_cast<std::int64_t>(r.check.dark_tiles)));
        o.emplace_back("leak_tiles", Value(static_cast<std::int64_t>(r.check.leak_tiles)));
        o.emplace_back("worst_leak", Value(fixed(r.check.worst_leak, 4)));
        o.emplace_back("nonfinite", Value(static_cast<std::int64_t>(r.check.nonfinite)));
        o.emplace_back("nonfinite_full", Value(static_cast<std::int64_t>(r.check.nonfinite_full)));
        o.emplace_back("black_tiles", Value(static_cast<std::int64_t>(r.check.black_tiles)));
        o.emplace_back("bright_tiles", Value(static_cast<std::int64_t>(r.check.bright_tiles)));
        o.emplace_back("failed", Value(static_cast<std::int64_t>(r.check.failed)));
        o.emplace_back("mssim", Value(fixed(r.perceptual.mssim, 4)));
        o.emplace_back("delta_e_mean", Value(fixed(r.perceptual.delta_e_mean, 3)));
        o.emplace_back("why", Value(r.check.why));
    }
    return Value(std::move(o));
}

bool write_png(const std::string& path, std::span<const std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) {
    assets::Image img;
    img.width = w;
    img.height = h;
    img.pixels.assign(rgba.begin(), rgba.end());
    return platform::write_file(path, assets::encode_png(img));
}

bool parse_size(std::string_view s, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = s.find('x');
    if (x == std::string_view::npos) return false;
    const auto num = [](std::string_view t, std::uint32_t& v) {
        if (t.empty() || t.size() > 5) return false;
        std::uint32_t n = 0;
        for (const char c : t) { if (c < '0' || c > '9') return false; n = n * 10 + static_cast<std::uint32_t>(c - '0'); }
        v = n;
        return n >= 32 && n <= 8192;
    };
    return num(s.substr(0, x), w) && num(s.substr(x + 1), h);
}

}  // namespace

int quality_matrix_command(std::span<const std::string_view> args) {
    Options o;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const std::string_view v = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        if (a == "--calibrate") { o.calibrate = true; continue; }
        if (a == "--require-pass") { o.require_pass = true; continue; }
        const bool takes = a == "--scenes" || a == "--profiles" || a == "--tiers" || a == "--keys" || a == "--project" || a == "--out" || a == "--stills" || a == "--size" || a == "--frames";
        if (!takes) { core::emit(core::Severity::Error, "renderer", "quality matrix: unknown option " + std::string(a)); return 2; }
        if (v.empty() || v.starts_with("--")) { core::emit(core::Severity::Error, "renderer", "quality matrix: " + std::string(a) + " needs a value"); return 2; }
        if (a == "--scenes") o.scenes = split_list(v);
        else if (a == "--profiles") o.profiles = split_list(v);
        else if (a == "--tiers") o.tiers = split_list(v);
        else if (a == "--stills") o.stills = v;
        else if (a == "--keys") {
            for (std::string& k : split_list(v)) {
                if (const std::size_t eq = k.find('='); eq != std::string::npos) { o.states[k.substr(0, eq)] = k.substr(eq + 1); k.resize(eq); }
                o.keys.push_back(std::move(k));
            }
        }
        else if (a == "--project") o.project = std::string(v);
        else if (a == "--out") o.out = std::string(v);
        else if (a == "--size") { if (!parse_size(v, o.width, o.height)) { core::emit(core::Severity::Error, "renderer", "quality matrix: --size WxH, 32 to 8192"); return 2; } }
        else if (a == "--frames") {
            const std::string text(v);
            char* end = nullptr;
            const unsigned long n = std::strtoul(text.c_str(), &end, 10);
            if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos || end == nullptr || *end != 0 || n > 100000) {
                core::emit(core::Severity::Error, "renderer", "quality matrix: --frames takes 0 to 100000");
                return 2;
            }
            o.frames = static_cast<std::uint32_t>(n);
        }
        ++i;
    }
    if (o.out.empty()) { core::emit(core::Severity::Error, "renderer", "quality matrix: --out <dir> missing"); return 2; }
    if (o.width % kCoherenceTilesX != 0 || o.height % kCoherenceTilesY != 0) { core::emit(core::Severity::Error, "renderer", "quality matrix: the size must be a multiple of 32 x 18"); return 2; }
    if (o.profiles.empty()) o.profiles = {"desktop", "low"};
    if (o.scenes.empty()) for (const QualityScene& s : quality_scenes()) o.scenes.emplace_back(s.name);
    for (const std::string& n : o.scenes)
        if (find_quality_scene(n) == nullptr) { core::emit(core::Severity::Error, "renderer", "quality matrix: no scene " + n); return 2; }
    // a profile names files of --out: one part that folds to itself
    for (const std::string& n : o.profiles)
        if (std::string folded, why; !platform::fold_relative(n, folded, why) || folded != n || n.find('/') != std::string::npos) { core::emit(core::Severity::Error, "renderer", "quality matrix: the profile " + platform::detail::quoted(n) + " is no file name"); return 2; }
    for (std::string& k : o.keys) {
        const RenderFeatureKey* f = find_render_feature_key(k);
        if (f == nullptr) { core::emit(core::Severity::Error, "renderer", "quality matrix: no key " + k); return 2; }
        if (f->key == k) continue;
        core::emit(core::Severity::Warning, "renderer", "quality matrix: " + former_render_feature_key_issue(k));
        if (const auto s = o.states.find(k); s != o.states.end()) { std::string state = s->second; o.states.erase(s); o.states[std::string(f->key)] = state; }
        k = f->key;
    }
    for (const auto& [k, state] : o.states) {
        const RenderFeatureKey* f = find_render_feature_key(k);
        if (f == nullptr) continue;
        Value parsed;
        std::string verr;
        if (!quality_value(k, state, parsed, verr)) {
            core::emit(core::Severity::Error, "renderer", "quality matrix: " + verr);
            return 2;
        }
        if (f->set_off != nullptr && state != f->off) {
            // a component key switches its components to the off-state only: another state would be tested under the off-state's name
            core::emit(core::Severity::Error, "renderer", "quality matrix: " + k + " is a component key; it takes its off-state " + std::string(f->off) + " only, not " + state);
            return 2;
        }
    }
    scene::Project project;
    if (!o.project.empty()) {
        std::string error;
        if (!project.open(o.project, error)) { core::emit(core::Severity::Error, "renderer", "quality matrix: " + error); return 1; }
    }
    const shaders::ProjectRootScope root_scope(o.project.empty() ? shaders::project_resolved_root() : project.resolved_root());
    if (!platform::create_directories(platform::join(o.out, "sheets")) || !platform::create_directories(platform::join(o.out, "failures"))) {
        core::emit(core::Severity::Error, "renderer", "quality matrix: cannot create " + o.out);
        return 1;
    }
    if (!o.stills.empty() && !platform::create_directories(o.stills)) {
        core::emit(core::Severity::Error, "renderer", "quality matrix: cannot create " + o.stills);
        return 1;
    }
    r::DeviceDesc dd;
    dd.name = "quality-matrix";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { core::emit(core::Severity::Error, "renderer", "quality matrix: a native graphics device is required"); return 1; }
    const Value empty(Object{});
    // every scene on the same workers, whichever runs first
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};

    struct Job { std::string scene, profile; Value full; std::vector<const RenderFeatureKey*> keys; bool expect = true, calibrated = false; std::size_t index = 0; std::string state; };
    std::vector<Job> jobs;
    if (o.calibrate) {
        for (const Calibration& c : kCalibration) {
            Job j;
            j.scene = std::string(c.scene);
            j.profile = c.tier.empty() ? "desktop" : "desktop-" + std::string(c.tier);
            core::json::ParseError perr;
            Value over;
            (void)core::json::parse(c.full, over, perr);
            const bool explicit_clipmap = over.find("scene_clipmap") != nullptr;
            if (c.tier.empty()) j.full = std::move(over);
            else {
                QualityRequest q;
                q.project_settings = &empty;
                q.profile = "desktop";
                q.tier = c.tier;
                j.full = resolve_quality(q).renderer;
                for (const auto& [k, v] : over.as_object()) j.full.set(k, v);
            }
            if (!explicit_clipmap) j.full.set("scene_clipmap", Value("off"));  // default calibration pins the open sky; explicit scene_clipmap pins the no-GI hemisphere look
            j.keys.push_back(find_render_feature_key(c.key));
            j.expect = c.expect_pass;
            j.state = std::string(c.state);
            j.calibrated = true;
            j.index = jobs.size() + 1;
            if (find_quality_scene(c.scene) == nullptr || j.keys.back() == nullptr) { core::emit(core::Severity::Error, "renderer", "quality matrix: calibration case " + std::string(c.key) + " in " + std::string(c.scene) + " is not in this build"); return 1; }
            jobs.push_back(std::move(j));
        }
    } else {
        const std::vector<std::string> tiers = o.tiers.empty() ? std::vector<std::string>{std::string()} : o.tiers;
        for (const std::string& sn : o.scenes)
            for (const std::string& pn : o.profiles)
                for (const std::string& tn : tiers) {
                    Job j;
                    j.scene = sn;
                    j.profile = tn.empty() ? pn : pn + "-" + tn;
                    QualityRequest q;
                    q.project_settings = o.project.empty() ? &empty : &project.settings();
                    q.profile = pn;
                    q.tier = tn;
                    for (const scene::Profile& p : project.profiles()) if (p.name == pn) q.profile_settings = &p.settings;
                    const QualityResolution res = resolve_quality(q);
                    if (!res.issues.empty()) { core::emit(core::Severity::Error, "renderer", "quality matrix: " + j.profile + ": " + res.issues.front()); return 2; }
                    j.full = res.renderer;
                    for (const RenderFeatureKey& k : render_feature_keys())
                        if (o.keys.empty() || std::find(o.keys.begin(), o.keys.end(), k.key) != o.keys.end()) j.keys.push_back(&k);
                    jobs.push_back(std::move(j));
                }
    }

    std::string csv = "scene,profile,key,state,off,verdict,gpu_ms_median,gpu_ms_p95,gpu_saved_ms,cpu_ms_median,footprint_mib,mean_ratio,black_rise_pp,clip_rise_pp,missing_tiles,worst_kept,leak_tiles,worst_leak,black_tiles,bright_tiles,failed,mssim,delta_e_mean,why,shadow_atlas,texture_bytes,gpu_frame_ms_median\n";
    std::string passes_csv = "scene,profile,key,pass,gpu_us_median\n";
    Array checks;
    std::map<std::string, std::map<std::string, std::vector<double>>> saved;  // key, profile: the GPU ms each scene saves
    int calibration_misses = 0;
    std::vector<std::string> failed_rows;
    for (const Job& job : jobs) {
        const QualityScene& qs = *find_quality_scene(job.scene);
        const Value scene_full = quality_variant_json(qs, job.full);
        std::string error;
        Shot full;
        bool absent = false;
        if (!render_variant(*dev, qs, o, job.full, nullptr, full, absent, error)) {
            core::emit(core::Severity::Error, "renderer", "quality matrix: " + job.scene + " " + job.profile + ": " + error);
            return 1;
        }
        const std::vector<std::uint8_t> full_srgb = to_srgb8(full.pixels);
        Row fr;
        fr.scene = job.scene;
        fr.profile = job.profile;
        fr.sha256 = full.sha256;
        const std::string full_frame = full.gpu_frame_ms.empty() ? "" : fixed(percentile(full.gpu_frame_ms, 0.5), 6);
        fr.gpu_median = percentile(full.gpu_ms, 0.5);
        fr.gpu_p95 = percentile(full.gpu_ms, 0.95);
        fr.cpu_median = percentile(full.cpu_ms, 0.5);
        fr.footprint_mib = static_cast<double>(full.footprint) / (1024.0 * 1024.0);
        Value full_row = row_json(fr, false, true);
        Array rooms;
        for (const std::string& room : full.rooms) rooms.emplace_back(Value(room));
        if (!full.rooms.empty()) std::printf("%s %s: %zu cameras and lights in a closed room without a reflection probe, the first %s\n", job.scene.c_str(), job.profile.c_str(), full.rooms.size(), full.rooms.front().c_str());
        full_row.set("probe_less_rooms", Value(std::move(rooms)));
        checks.emplace_back(std::move(full_row));
        csv += fr.scene + "," + fr.profile + ",,,,full," + fixed(fr.gpu_median, 3) + "," + fixed(fr.gpu_p95, 3) + ",0," + fixed(fr.cpu_median, 3) + "," + fixed(fr.footprint_mib, 1) + ",,,,,,,,,,,,,," + std::to_string(full.shadow_atlas) + "," + std::to_string(full.texture_bytes) + "," + full_frame + "\n";
        for (const auto& [name, us] : full.pass_us) passes_csv += fr.scene + "," + fr.profile + ",," + name + "," + fixed(percentile(us, 0.5), 1) + "\n";
        constexpr std::uint32_t kCellW = 480, kCellH = 270, kColumns = 2;
        std::vector<std::vector<std::uint8_t>> cells{full_srgb};
        std::string sheet_index = "0 full\n";
        std::printf("%s %s: full, gpu %.3f ms, frame GPU %s\n", job.scene.c_str(), job.profile.c_str(), fr.gpu_median,
                    full_frame.empty() ? "unavailable" : (full_frame + " ms").c_str());
        for (const RenderFeatureKey* k : job.keys) {
            Value variant;
            std::string state;
            const bool component = k->sw == SwitchKind::Component && k->set_off != nullptr && k->status != OffStatus::NotApplicable;
            const auto given = o.states.find(std::string(k->key));
            const std::string off_state = !job.state.empty() ? job.state : given != o.states.end() ? given->second : std::string(k->off);
            if (!component && !off_json(*k, off_state, given != o.states.end(), scene_full, full.settings, variant, state)) {
                if (job.calibrated) { core::emit(core::Severity::Error, "renderer", "quality matrix: calibration key " + std::string(k->key) + " is already off in " + job.scene); return 1; }
                continue;
            }
            Shot off;
            if (!render_variant(*dev, qs, o, component ? job.full : variant, component ? k : nullptr, off, absent, error)) {
                core::emit(core::Severity::Error, "renderer", "quality matrix: " + job.scene + " " + job.profile + " " + std::string(k->key) + ": " + error);
                return 1;
            }
            if (absent) continue;
            Row row;
            row.scene = job.scene;
            row.profile = job.profile;
            row.key = std::string(k->key);
            row.state = component ? "auto" : state;
            row.off = component ? std::string(k->off) : off_state;
            if (k->sw == SwitchKind::Settings && k->status == OffStatus::NotApplicable) {
                if (const Value* applied = off.settings.find(k->setting)) row.off = text_of(*applied);
            }
            row.sha256 = off.sha256;
            row.check = check_coherence(full.pixels, off.pixels, o.width, o.height, coherence_bounds_of(*k));
            const std::vector<std::uint8_t> off_srgb = to_srgb8(off.pixels);
            row.perceptual = perceptual_difference(full_srgb, off_srgb, o.width, o.height);
            const std::string variant_frame = off.gpu_frame_ms.empty() ? "" : fixed(percentile(off.gpu_frame_ms, 0.5), 6);
            row.gpu_median = percentile(off.gpu_ms, 0.5);
            row.gpu_p95 = percentile(off.gpu_ms, 0.95);
            row.cpu_median = percentile(off.cpu_ms, 0.5);
            row.footprint_mib = static_cast<double>(off.footprint) / (1024.0 * 1024.0);
            const double saved_ms = fr.gpu_median - row.gpu_median;
            if (o.frames > 0) saved[row.key][job.profile].push_back(saved_ms);
            checks.emplace_back(row_json(row, job.calibrated, job.expect));
            csv += row.scene + "," + row.profile + "," + row.key + "," + row.state + "," + row.off + "," + (row.check.pass ? "pass" : "fail") + "," + fixed(row.gpu_median, 3) + "," +
                   fixed(row.gpu_p95, 3) + "," + fixed(saved_ms, 3) + "," + fixed(row.cpu_median, 3) + "," + fixed(row.footprint_mib, 1) + "," + fixed(row.check.mean_ratio, 4) + "," +
                   fixed(row.check.black_rise_pp, 3) + "," + fixed(row.check.clip_rise_pp, 3) + "," + std::to_string(row.check.missing_tiles) + "," + fixed(row.check.worst_kept, 4) + "," +
                   std::to_string(row.check.leak_tiles) + "," + fixed(row.check.worst_leak, 4) + "," + std::to_string(row.check.black_tiles) + "," +
                   std::to_string(row.check.bright_tiles) + "," + std::to_string(row.check.failed) + "," + fixed(row.perceptual.mssim, 4) + "," + fixed(row.perceptual.delta_e_mean, 3) + ",\"" +
                   row.check.why + "\"," + std::to_string(off.shadow_atlas) + "," + std::to_string(off.texture_bytes) + "," + variant_frame + "\n";
            for (const auto& [name, us] : off.pass_us) passes_csv += row.scene + "," + row.profile + "," + row.key + "," + name + "," + fixed(percentile(us, 0.5), 1) + "\n";
            sheet_index += std::to_string(cells.size()) + " " + row.key + "=" + row.off + " " + (row.check.pass ? "pass" : "fail") + "\n";
            cells.push_back(off_srgb);
            const std::string stem = job.scene + "-" + job.profile + "-" + row.key;
            if (!o.stills.empty()) {
                const std::string path = platform::join(o.stills, stem + (job.calibrated ? "-" + std::to_string(job.index) : ""));
                if (!write_png(path + "-full.png", full_srgb, o.width, o.height) || !write_png(path + "-variant.png", off_srgb, o.width, o.height)) {
                    core::emit(core::Severity::Error, "renderer", "quality matrix: cannot write the stills of " + stem);
                    return 1;
                }
            }
            if (!row.check.pass && (!write_png(platform::join(platform::join(o.out, "failures"), stem + ".png"), off_srgb, o.width, o.height) ||
                                    !write_png(platform::join(platform::join(o.out, "failures"), job.scene + "-" + job.profile + "-full.png"), full_srgb, o.width, o.height))) {
                core::emit(core::Severity::Error, "renderer", "quality matrix: cannot write the failure images of " + stem);
                return 1;
            }
            const bool miss = job.calibrated && row.check.pass != job.expect;
            if (miss) ++calibration_misses;
            if (!job.calibrated && !row.check.pass) failed_rows.push_back(job.scene + " " + job.profile + " " + row.key + "=" + row.off);
            std::printf("  %s=%s: %s%s%s, gpu saved %.3f ms, frame GPU %s\n", row.key.c_str(), row.off.c_str(), row.check.pass ? "pass" : "fail", row.check.why.empty() ? "" : " (", row.check.why.empty() ? "" : (row.check.why + ")").c_str(), saved_ms,
                        variant_frame.empty() ? "unavailable" : (variant_frame + " ms").c_str());
            if (job.calibrated) std::printf("  calibration: expected %s, %s\n", job.expect ? "pass" : "fail", miss ? "MISSED" : "met");
        }
        const std::uint32_t rows = static_cast<std::uint32_t>((cells.size() + kColumns - 1) / kColumns), sheet_w = kCellW * kColumns, sheet_h = kCellH * rows;
        std::vector<std::uint8_t> sheet(static_cast<std::size_t>(sheet_w) * sheet_h * 4, 0);
        for (std::size_t c = 0; c < cells.size(); ++c)
            blit_cell(cells[c], o.width, o.height, sheet, sheet_w, static_cast<std::uint32_t>(c % kColumns) * kCellW, static_cast<std::uint32_t>(c / kColumns) * kCellH, kCellW, kCellH);
        const std::string sheet_stem = platform::join(platform::join(o.out, "sheets"), job.scene + "-" + job.profile + (job.calibrated ? "-" + std::string(job.keys.front()->key) + "-" + std::to_string(job.index) : ""));
        if (!write_png(sheet_stem + ".png", sheet, sheet_w, sheet_h) || !platform::write_text(sheet_stem + ".txt", sheet_index)) {
            core::emit(core::Severity::Error, "renderer", "quality matrix: cannot write " + sheet_stem);
            return 1;
        }
    }
    std::string cost = "| key | profile | scenes | GPU saved, median ms | min | max |\n|---|---|---|---|---|---|\n";
    for (const auto& [key, per_profile] : saved)
        for (const auto& [profile, v] : per_profile)
            cost += "| `" + key + "` | " + profile + " | " + std::to_string(v.size()) + " | " + fixed(percentile(v, 0.5), 3) + " | " + fixed(*std::min_element(v.begin(), v.end()), 3) + " | " +
                    fixed(*std::max_element(v.begin(), v.end()), 3) + " |\n";
    Object doc;
    doc.emplace_back("format", Value("jage-quality-matrix"));
    doc.emplace_back("version", Value(2));
    doc.emplace_back("size", Value(std::to_string(o.width) + "x" + std::to_string(o.height)));
    doc.emplace_back("rows", Value(std::move(checks)));
    if (!platform::write_text(platform::join(o.out, "table.csv"), csv) || !platform::write_text(platform::join(o.out, "passes.csv"), passes_csv) ||
        !platform::write_text(platform::join(o.out, "cost.md"), cost) || !platform::write_text(platform::join(o.out, "checks.json"), core::json::write(Value(std::move(doc))))) {
        core::emit(core::Severity::Error, "renderer", "quality matrix: cannot write the tables into " + o.out);
        return 1;
    }
    if (o.calibrate) std::printf("calibration: %zu cases, %d missed\n", jobs.size(), calibration_misses);
    if (o.require_pass) {
        for (const std::string& f : failed_rows) std::printf("failed: %s\n", f.c_str());
        std::printf("require-pass: %zu rows failed\n", failed_rows.size());
        if (!failed_rows.empty()) return 1;
    }
    return calibration_misses == 0 ? 0 : 1;
}

namespace {

bool set_quality_key(std::string_view pair, Value& keys, std::string& error) {
    const auto eq = pair.find('=');
    if (eq == std::string_view::npos || eq == 0 || eq + 1 >= pair.size()) { error = "--set takes key=value"; return false; }
    Value state;
    if (!quality_value(pair.substr(0, eq), pair.substr(eq + 1), state, error)) return false;
    keys.set(std::string(pair.substr(0, eq)), std::move(state));
    return true;
}

QualityResolution scene_quality(const scene::Project& project, bool has_project, std::string_view profile, std::string_view tier, const Value& keys) {
    const Value empty(Object{});
    QualityRequest q;
    q.project_settings = has_project ? &project.settings() : &empty;
    q.profile = profile;
    q.tier = tier;
    q.command_keys = &keys;
    for (const scene::Profile& p : project.profiles()) if (p.name == profile) q.profile_settings = &p.settings;
    return resolve_quality(q);
}

// A tier's renderer object for a scene: the project's and profile's resolution of the tier over the engine defaults.
bool change_tier_json(const QualityScene& qs, const scene::Project& project, bool has_project, std::string_view profile, std::string_view tier, const Value& keys, Value& out, std::string& error) {
    const QualityResolution res = scene_quality(project, has_project, profile, tier, keys);
    if (!res.issues.empty()) { error = res.issues.front(); return false; }
    out = quality_variant_json(qs, res.renderer);
    return true;
}

struct ChangeFrame {
    std::uint32_t tier = 0;
    double ms = 0;
    double visible_ms = 0, change_ms = 0, change_gpu_ms = 0;  // the frame's render and wait, after_frame on the CPU, then the wait for its GPU work
    std::uint64_t device_bytes = 0;                           // live GPU memory after the frame (rhi::Device::memory_by_name)
    std::uint64_t objects = 0;
    bool commit = false, warm = false, equal = false;
    std::string off;  // what an unequal frame after the commit has beside the fresh start's
};

// the pixels two frames of one size differ in, by how much at most and inside which rectangle
std::string frame_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint32_t w) {
    if (a.size() != b.size() || w == 0) return "another size";
    std::size_t pixels = 0;
    int most = 0;
    std::uint32_t x0 = w, y0 = 0xFFFFFFFFu, x1 = 0, y1 = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) {
        int d = 0;
        for (std::size_t c = i; c < i + 4; ++c) d = std::max(d, std::abs(static_cast<int>(a[c]) - static_cast<int>(b[c])));
        if (d == 0) continue;
        const auto x = static_cast<std::uint32_t>(i / 4 % w), y = static_cast<std::uint32_t>(i / 4 / w);
        ++pixels;
        most = std::max(most, d);
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    return std::to_string(pixels) + " pixels by at most " + std::to_string(most) + " of 255 inside " + std::to_string(x0) + "," + std::to_string(y0) + " to " + std::to_string(x1) + "," + std::to_string(y1);
}

struct ChangeRun {
    std::vector<ChangeFrame> frames;
    std::vector<std::size_t> begin;  // each tier's first frame; a timed block runs on until its commit
    std::vector<std::uint8_t> last;
    std::uint64_t resident_before = 0, resident_peak = 0;
    std::vector<std::uint64_t> texture_bytes;  // the texture store's level bytes at each block's end
    // per block: live GPU memory by name in the frame before the request, at the block's largest total, at its end
    std::vector<std::vector<r::MemoryUse>> memory_before, memory_peak, memory_after;
    QualityChangeStats stats;
    TextureStore::MipLimitStats mip;
};

constexpr std::uint32_t kAfterCommit = 4;    // the frames after a commit that still count to the change's worst frame
constexpr std::uint32_t kSettledFrames = 4;  // the fewest frames a block's settled median is taken from
constexpr std::int64_t kCommitWaitNs = 240'000'000'000;  // how long a block waits for its commit past frames * 50 (a CPU device's replay)

// The --set keys no renderer object names, over a scene's settings.
void set_unnamed_keys(RenderSettings& s, const Value& keys) {
    for (const auto& [name, value] : keys.as_object())
        if (const RenderFeatureKey* key = find_render_feature_key(name)) (void)apply_unnamed_value(s, key->key, &value);
}

// The scene's first `frames` frames from a fresh start at `json`.
bool change_fresh_frames(r::Device& dev, const QualityScene& qs, const Value& json, const Value& keys, std::string_view folder, std::uint32_t w, std::uint32_t h, std::uint32_t frames, std::vector<std::vector<std::uint8_t>>& out,
                         std::uint64_t& texture_bytes, std::string& error) {
    Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    RenderSettings tier;
    std::vector<std::string> issues;
    render_settings_from_json(json, tier, issues);
    const QualitySceneVisit visit = [&](ecs::World& world, const RenderSettings& base) -> bool {
        RenderSettings s = quality_change_start_settings(rnd, json, folder, base, w, h, issues);
        set_unnamed_keys(s, keys);
        out.assign(frames, {});
        for (std::uint32_t f = 0; f < frames; ++f) if (!rnd.render_to_image(world, s, out[f], error)) return false;
        texture_bytes = rnd.textures().image_bytes();
        return true;
    };
    rnd.textures().set_mip_limit(tier.texture_mip_limit);
    return qs.run(rnd, tier, visit, error);
}

// From tiers[0] through each next tier, `frames` frames each: timed through a waited graph, or (images) each compared with
// the fresh start's frame of its tier at the same age, the hidden frame before a commit being that start's first.
bool change_run(r::Device& dev, const QualityScene& qs, const std::vector<Value>& tiers, const std::vector<std::vector<std::vector<std::uint8_t>>>& fresh, const std::vector<std::uint8_t>& list,
                const Value& keys, std::string_view folder, std::uint32_t w, std::uint32_t h, std::uint32_t frames, bool images, ChangeRun& out, std::string& error) {
    Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    RenderSettings first;
    std::vector<std::string> issues;
    render_settings_from_json(tiers[0], first, issues);
    const QualitySceneVisit visit = [&](ecs::World& world, const RenderSettings& base) -> bool {
        RenderSettings s = quality_change_start_settings(rnd, tiers[0], folder, base, w, h, issues);
        set_unnamed_keys(s, keys);
        r::TextureDesc td;
        td.width = w;
        td.height = h;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "quality-change-target";
        const r::TextureHandle target = dev.create_texture(td);
        rg::Graph graph(dev);
        QualityChange sw;
        sw.set_blocking(images);  // the compared run commits at its second frame, so every age has its fresh frame
        bool ok = true;
        std::vector<std::uint8_t> image;
        out.resident_before = platform::resident_bytes();
        out.resident_peak = out.resident_before;
        for (std::uint32_t t = 0; t < tiers.size() && ok; ++t) {
            if (!images) out.memory_before.push_back(dev.memory_by_name());
            if (t > 0) sw.request(tiers[t], std::string(folder), list);
            std::int64_t age = t == 0 ? 0 : -1;
            out.begin.push_back(out.frames.size());
            bool seen = t == 0;
            std::uint32_t seen_at = 0;
            std::uint64_t peak = 0;
            std::vector<r::MemoryUse> peak_uses;
            // a timed block runs on until its commit, then through the frames after it and the target's settled ones
            const std::int64_t block_start = platform::monotonic_ns();
            const auto waiting = [&](std::uint32_t f) { return f < frames * 50 || platform::monotonic_ns() - block_start < kCommitWaitNs; };
            for (std::uint32_t f = 0; ok && (f < frames || (!seen && waiting(f)) || (!images && seen && f <= seen_at + kAfterCommit + kSettledFrames)); ++f) {
                ChangeFrame fr;
                fr.tier = t;
                s = sw.frame_settings(s);
                // memory: every sun level draws every frame, the working set a tier keeps under a moving camera (manual 15, "Sun shadow cache")
                if (!images) s.sun_shadow_cache = false;
                fr.commit = sw.committed();
                if (fr.commit) { age = 1; seen = true; seen_at = f; }
                const std::uint64_t before = r::compiled_objects();
                const std::int64_t t0 = platform::monotonic_ns();
                if (images) {
                    ok = rnd.render_to_image(world, s, image, error);
                    const std::vector<std::uint8_t>* other = age >= 0 ? &fresh[t][static_cast<std::size_t>(std::min<std::int64_t>(age, static_cast<std::int64_t>(fresh[t].size()) - 1))] : nullptr;
                    fr.equal = ok && other != nullptr && image == *other;
                    if (ok && other != nullptr && !fr.equal) fr.off = frame_difference(image, *other, w);
                } else {
                    dev.begin_frame();
                    graph.begin();
                    const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "quality-change-target");
                    rnd.render(world, graph, id, s);
                    graph.export_resource(id, r::ResourceState::Common);
                    if (!graph.compile()) { error = "render graph did not compile"; ok = false; }
                    else graph.execute();
                    dev.end_frame();
                    dev.wait_idle();
                }
                const std::int64_t t1 = platform::monotonic_ns();
                fr.warm = sw.pending();
                if (ok) ok = sw.after_frame(rnd, world, s, false, error, false, images ? nullptr : &graph);
                const std::int64_t t2 = platform::monotonic_ns();
                if (fr.warm && !images) dev.wait_idle();
                fr.objects = r::compiled_objects() - before;
                const std::int64_t t3 = platform::monotonic_ns();
                fr.ms = static_cast<double>(t3 - t0) / 1e6;
                fr.visible_ms = static_cast<double>(t1 - t0) / 1e6;
                fr.change_ms = static_cast<double>(t2 - t1) / 1e6;
                fr.change_gpu_ms = static_cast<double>(t3 - t2) / 1e6;
                if (!images) {
                    std::vector<r::MemoryUse> uses = dev.memory_by_name();
                    fr.device_bytes = memory_total(uses);
                    if (fr.device_bytes > peak) { peak = fr.device_bytes; peak_uses = std::move(uses); }
                }
                out.resident_peak = std::max(out.resident_peak, platform::resident_bytes());
                out.frames.push_back(fr);
                if (age >= 0) ++age;
            }
            out.texture_bytes.push_back(rnd.textures().image_bytes());
            if (!images) { out.memory_peak.push_back(std::move(peak_uses)); out.memory_after.push_back(dev.memory_by_name()); }
        }
        out.begin.push_back(out.frames.size());
        out.last = image;
        out.stats = sw.stats();
        out.mip = rnd.textures().mip_limit_stats();
        dev.wait_idle();
        graph.release();
        dev.destroy(target);
        return ok;
    };
    rnd.textures().set_mip_limit(first.texture_mip_limit);
    return qs.run(rnd, first, visit, error);
}

}  // namespace

bool sun_cache_settings(Renderer& renderer, const QualityScene& scene, std::string_view tier, const RenderSettings& base, RenderSettings& out, std::string& error) {
    const Value empty(Object{});
    QualityRequest q;
    q.project_settings = &empty;
    q.profile = "desktop";
    q.tier = tier;
    const QualityResolution res = resolve_quality(q);
    if (!res.issues.empty()) { error = res.issues.front(); return false; }
    const Value json = quality_variant_json(scene, res.renderer);
    std::vector<std::string> issues;
    out = base;
    if (has_features(json)) (void)apply_renderer_json(renderer, json, {}, out, issues);
    else render_settings_from_json(json, out, issues);
    if (!issues.empty()) { error = issues.front(); return false; }
    return true;
}

// jage shadow levels|cost (manual 15, "Shadow levels"): each scene at each tier through the matrix's variant path; cache: sun_shadow_cache_scene.cpp.
int shadow_command(std::span<const std::string_view> args) {
    const std::string_view what = args.empty() ? std::string_view{} : args[0];
    if (what == "cache") return shadow_cache_command(args.subspan(1));
    if (what != "levels" && what != "cost") { core::emit(core::Severity::Error, "renderer", "shadow: levels, cost or cache expected"); return 2; }
    const bool cost = what == "cost";
    Options o;
    o.scenes = {"test-scene", "hlod", "lamp-room"};
    o.tiers = {"low", "medium", "high"};
    o.frames = cost ? 96 : 0;
    if (!cost) { o.width = 640; o.height = 360; }
    std::string profile = "desktop";
    Value keys(Object{});
    double distance = 0, strut_mm = 0;
    bool json = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") { json = true; continue; }
        const bool takes = a == "--scenes" || a == "--tiers" || a == "--profile" || a == "--size" || a == "--out" || a == "--project" || a == "--set" || a == "--at" || a == "--strut-mm" || (cost && a == "--frames");
        if (!takes) { core::emit(core::Severity::Error, "renderer", "shadow " + std::string(what) + ": unknown option " + std::string(a)); return 2; }
        const std::string_view v = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        if (v.empty() || v.starts_with("--")) { core::emit(core::Severity::Error, "renderer", "shadow " + std::string(what) + ": " + std::string(a) + " needs a value"); return 2; }
        ++i;
        if (a == "--scenes") o.scenes = split_list(v);
        else if (a == "--tiers") o.tiers = split_list(v);
        else if (a == "--project") o.project = v;
        else if (a == "--set") {
            std::string why;
            if (!set_quality_key(v, keys, why)) { core::emit(core::Severity::Error, "renderer", "shadow: " + why); return 2; }
        } else if (a == "--at" || a == "--strut-mm") {
            Value number;
            core::json::ParseError parse;
            if (!core::json::parse(v, number, parse) || !number.is_number() || !std::isfinite(number.as_double()) || number.as_double() <= 0) {
                core::emit(core::Severity::Error, "renderer", "shadow: " + std::string(a) + " takes a positive number");
                return 2;
            }
            (a == "--at" ? distance : strut_mm) = number.as_double();
        }
        else if (a == "--profile") profile = std::string(v);
        else if (a == "--out") o.out = std::string(v);
        else if (a == "--size") { if (!parse_size(v, o.width, o.height)) { core::emit(core::Severity::Error, "renderer", "shadow: --size WxH, 32 to 8192"); return 2; } }
        else {
            const std::string text(v);
            if (text.find_first_not_of("0123456789") != std::string::npos || text.size() > 5 || std::strtoul(text.c_str(), nullptr, 10) == 0) { core::emit(core::Severity::Error, "renderer", "shadow cost: --frames takes 1 to 99999"); return 2; }
            o.frames = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
        }
    }
    for (const std::string& n : o.scenes)
        if (find_quality_scene(n) == nullptr) { core::emit(core::Severity::Error, "renderer", "shadow: no scene " + n); return 2; }
    if (strut_mm > 0 && distance == 0) { core::emit(core::Severity::Error, "renderer", "shadow: --strut-mm needs --at in metres"); return 2; }
    scene::Project project;
    if (!o.project.empty()) {
        std::string why;
        if (!project.open(o.project, why)) { core::emit(core::Severity::Error, "renderer", "shadow: " + why); return 1; }
    }
    const shaders::ProjectRootScope root_scope(o.project.empty() ? shaders::project_resolved_root() : project.resolved_root());
    if (!o.out.empty() && !platform::create_directories(o.out)) { core::emit(core::Severity::Error, "renderer", "shadow: cannot create " + o.out); return 1; }
    r::DeviceDesc dd;
    dd.name = "shadow-levels";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { core::emit(core::Severity::Error, "renderer", "shadow: a native graphics device is required"); return 1; }
    if (cost && !dev->capabilities().timestamps) { core::emit(core::Severity::Error, "renderer", "shadow cost: the device gives no GPU timestamps"); return 1; }
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    Array rows;
    std::string samples;
    std::string text = cost ? "| scene | tier | levels | sun passes cached, GPU median ms | sun passes uncached | frame cached, GPU median ms | frame uncached | frame without shadows ms |\n|---|---|---|---|---|---|---|---|\n" : "";
    for (const std::string& sn : o.scenes)
        for (const std::string& tn : o.tiers) {
            const QualityScene& qs = *find_quality_scene(sn);
            const QualityResolution res = scene_quality(project, !o.project.empty(), profile, tn, keys);
            if (!res.issues.empty()) { core::emit(core::Severity::Error, "renderer", "shadow: " + tn + ": " + res.issues.front()); return 2; }
            Value levels;
            o.on_still = [&levels, distance, strut_mm](Renderer& rnd) { levels = shadow_levels_json(rnd, distance, strut_mm); };
            Shot full;
            bool absent = false;
            std::string error;
            if (!render_variant(*dev, qs, o, res.renderer, nullptr, full, absent, error)) { core::emit(core::Severity::Error, "renderer", "shadow: " + sn + " " + tn + ": " + error); return 1; }
            if (levels.type() != core::json::Type::Object) { core::emit(core::Severity::Error, "renderer", "shadow: " + sn + " " + tn + ": no still was drawn"); return 1; }
            std::string sizes;
            if (const Value* suns = levels.find("suns"); suns != nullptr && !suns->as_array().empty())
                for (const Value& l : suns->as_array().front().find("levels")->as_array()) sizes += (sizes.empty() ? "" : "/") + std::to_string(l.find("size")->as_int());
            Object row;
            row.emplace_back("scene", Value(sn));
            row.emplace_back("tier", Value(tn));
            row.emplace_back("width", Value(static_cast<std::int64_t>(o.width)));
            row.emplace_back("height", Value(static_cast<std::int64_t>(o.height)));
            if (!o.out.empty()) {
                const std::string png = platform::join(o.out, sn + "-" + tn + ".png");
                if (!write_png(png, to_srgb8(full.pixels), o.width, o.height)) { core::emit(core::Severity::Error, "renderer", "shadow: cannot write " + png); return 1; }
                row.emplace_back("still", Value(png));
            }
            if (cost) {
                Value off_json = res.renderer;
                off_json.set("shadows", Value(false));
                Shot off;
                o.on_still = {};
                if (!render_variant(*dev, qs, o, off_json, nullptr, off, absent, error)) { core::emit(core::Severity::Error, "renderer", "shadow: " + sn + " " + tn + " without shadows: " + error); return 1; }
                // the same frames with every sun level drawn every frame (manual 15, "Sun shadow cache")
                Value uncached_json = res.renderer;
                uncached_json.set("sun_shadow_cache", Value(false));
                Shot uncached;
                if (!render_variant(*dev, qs, o, uncached_json, nullptr, uncached, absent, error)) { core::emit(core::Severity::Error, "renderer", "shadow: " + sn + " " + tn + " uncached: " + error); return 1; }
                std::string wrong;
                if (full.gpu_ms.empty() || off.gpu_ms.empty() || uncached.gpu_ms.empty()) wrong = "the device timed no frame on the GPU in " + std::to_string(o.frames) + " frames; give more --frames";
                else if (!uncached.pass_us.contains("shadows")) wrong = "no shadows pass was timed";
                else if (off.pass_us.contains("shadows")) wrong = "the run without shadows drew the shadows pass";
                if (!wrong.empty()) { core::emit(core::Severity::Error, "renderer", "shadow cost: " + sn + " " + tn + ": " + wrong); return 1; }
                const double shadow_ms = percentile(full.sun_shadow_us, 0.5) / 1000.0, uncached_shadow_ms = percentile(uncached.sun_shadow_us, 0.5) / 1000.0;
                const double frame_ms = percentile(full.gpu_ms, 0.5), uncached_ms = percentile(uncached.gpu_ms, 0.5), off_ms = percentile(off.gpu_ms, 0.5);
                row.emplace_back("frames", Value(static_cast<std::int64_t>(o.frames)));
                row.emplace_back("shadow_pass_ms", Value(shadow_ms));
                row.emplace_back("shadow_pass_uncached_ms", Value(uncached_shadow_ms));
                row.emplace_back("frame_ms", Value(frame_ms));
                row.emplace_back("frame_uncached_ms", Value(uncached_ms));
                row.emplace_back("frame_without_shadows_ms", Value(off_ms));
                text += "| " + sn + " | " + tn + " | " + sizes + " | " + fixed(shadow_ms, 3) + " | " + fixed(uncached_shadow_ms, 3) + " | " + fixed(frame_ms, 3) + " | " + fixed(uncached_ms, 3) + " | " + fixed(off_ms, 3) + " |\n";
            } else {
                text += sn + " " + tn + ": atlas " + std::to_string(levels.find("atlas")->as_int()) + ", " + std::to_string(levels.find("records")->as_int()) + " records, the suns' share " + fixed(levels.find("sun_share")->as_double(), 4) + "\n";
                for (const Value& sun : levels.find("suns")->as_array()) {
                    text += "  sun of light " + std::to_string(sun.find("light")->as_int()) + "\n";
                    for (const Value& l : sun.find("levels")->as_array()) {
                        const Array& c = l.find("centre")->as_array();
                        const Array& t = l.find("tile")->as_array();
                        text += "    level " + std::to_string(l.find("level")->as_int()) + ": radius " + fixed(l.find("radius")->as_double(), 2) + " m, texel " + fixed(l.find("texel")->as_double() * 1000.0, 1) + " mm, " +
                                std::to_string(l.find("size")->as_int()) + " texels at (" + std::to_string(t[0].as_int()) + ", " + std::to_string(t[1].as_int()) + "), atlas share " + fixed(l.find("atlas_share")->as_double(), 4) +
                                ", record " + std::to_string(l.find("record")->as_int()) + ", centre (" + fixed(c[0].as_double(), 3) + ", " + fixed(c[1].as_double(), 3) + ", " + fixed(c[2].as_double(), 3) + ")\n";
                    }
                    std::string at;
                    for (const Value& d : sun.find("texel_at")->as_array()) at += (at.empty() ? "" : ", ") + fixed(d.find("distance")->as_double(), 0) + " m " + fixed(d.find("texel")->as_double() * 1000.0, 1) + " mm";
                    text += "    texel by distance: " + at + "\n";
                }
            }
            if (!json && distance > 0) for (const Value& sun : levels.find("suns")->as_array()) {
                const Value& sample = *sun.find("sample");
                samples += sn + " " + tn + " sun " + std::to_string(sun.find("light")->as_int()) + " at " + fixed(distance, 2) + " m: ";
                if (sample.find("in_range")->as_bool()) {
                    samples += "level " + std::to_string(sample.find("level")->as_int()) + ", " + fixed(sample.find("texel_mm")->as_double(), 1) + " mm/texel, nominal filter " +
                               std::to_string(sample.find("filter_texels")->as_int()) + " texels (" + fixed(sample.find("filter_mm")->as_double(), 1) + " mm)";
                } else samples += "outside the shadow levels";
                if (strut_mm > 0) samples += ", " + fixed(strut_mm, 1) + " mm projected strut shadow estimate: " + sample.find("shadow_estimate")->as_string();
                samples += "\n";
            }
            row.emplace_back("levels", std::move(levels));
            rows.emplace_back(Value(std::move(row)));
        }
    const std::string out = json ? core::json::write(Value(Object{{"rows", Value(std::move(rows))}})) : text + samples;
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}

int quality_change_command(std::span<const std::string_view> args) {
    std::vector<std::string> scenes{"test-scene", "weather-stage"}, tiers{"low", "high", "low"};
    std::string profile = "desktop", out_dir, project_dir;
    std::uint32_t width = 640, height = 360, frames = 24;
    bool require = false;
    double max_rise_mib = 0, max_overlap_mib = 0, max_rise_software_mib = 0;
    Value keys(Object{});  // --set key=value: registry keys of the command-line layer in every tier
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const std::string_view v = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        if (a == "--require") { require = true; continue; }
        const bool takes = a == "--scenes" || a == "--tiers" || a == "--profile" || a == "--project" || a == "--out" || a == "--size" || a == "--frames" || a == "--max-rise-mib" || a == "--max-overlap-mib" || a == "--max-rise-software-mib" || a == "--set";
        if (!takes) { core::emit(core::Severity::Error, "renderer", "quality change: unknown option " + std::string(a)); return 2; }
        if (v.empty() || v.starts_with("--")) { core::emit(core::Severity::Error, "renderer", "quality change: " + std::string(a) + " needs a value"); return 2; }
        if (a == "--scenes") scenes = split_list(v);
        else if (a == "--tiers") tiers = split_list(v);
        else if (a == "--set") {
            std::string why;
            if (!set_quality_key(v, keys, why)) { core::emit(core::Severity::Error, "renderer", "quality change: " + why); return 2; }
        }
        else if (a == "--profile") profile = std::string(v);
        else if (a == "--project") project_dir = std::string(v);
        else if (a == "--out") out_dir = std::string(v);
        else if (a == "--max-rise-mib" || a == "--max-overlap-mib" || a == "--max-rise-software-mib") {
            std::uint32_t n = 0;
            for (const char c : v) n = c >= '0' && c <= '9' && n < 1000000 ? n * 10 + static_cast<std::uint32_t>(c - '0') : 10000000;
            if (n == 0 || n > 1000000) { core::emit(core::Severity::Error, "renderer", "quality change: " + std::string(a) + " takes 1 to 1000000"); return 2; }
            (a == "--max-rise-mib" ? max_rise_mib : a == "--max-overlap-mib" ? max_overlap_mib : max_rise_software_mib) = n;
        }
        else if (a == "--size") { if (!parse_size(v, width, height)) { core::emit(core::Severity::Error, "renderer", "quality change: --size WxH, 32 to 8192"); return 2; } }
        else {
            std::uint32_t n = 0;
            for (const char c : v) n = c >= '0' && c <= '9' && n < 10000 ? n * 10 + static_cast<std::uint32_t>(c - '0') : 100000;
            if (n < 8 || n > 9999) { core::emit(core::Severity::Error, "renderer", "quality change: --frames takes 8 to 9999"); return 2; }
            frames = n;
        }
        ++i;
    }
    if (tiers.size() < 2) { core::emit(core::Severity::Error, "renderer", "quality change: --tiers names at least two tiers, the first the start"); return 2; }
    for (const std::string& n : scenes) if (find_quality_scene(n) == nullptr) { core::emit(core::Severity::Error, "renderer", "quality change: no scene " + n); return 2; }
    scene::Project project;
    if (!project_dir.empty()) {
        std::string error;
        if (!project.open(project_dir, error)) { core::emit(core::Severity::Error, "renderer", "quality change: " + error); return 1; }
    }
    const shaders::ProjectRootScope root_scope(project_dir.empty() ? shaders::project_resolved_root() : project.resolved_root());
    if (!out_dir.empty() && !platform::create_directories(out_dir)) { core::emit(core::Severity::Error, "renderer", "quality change: cannot create " + out_dir); return 1; }
    r::DeviceDesc dd;
    dd.name = "quality-change";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { core::emit(core::Severity::Error, "renderer", "quality change: a native graphics device is required"); return 1; }
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    Array rows;
    bool failed = false;
    for (const std::string& sn : scenes) {
        const QualityScene& qs = *find_quality_scene(sn);
        std::string error;
        std::vector<Value> jsons(tiers.size());
        std::vector<std::vector<std::vector<std::uint8_t>>> fresh(tiers.size());
        std::vector<std::uint64_t> fresh_bytes(tiers.size(), 0);
        // the fresh starts record the pipeline list a build's census would ship for these tiers (manual 28)
        r::record_pipelines(true);
        for (std::size_t t = 0; t < tiers.size(); ++t) {
            if (!change_tier_json(qs, project, !project_dir.empty(), profile, tiers[t], keys, jsons[t], error)) {
                core::emit(core::Severity::Error, "renderer", "quality change: " + sn + " " + tiers[t] + ": " + error);
                return 1;
            }
            // a running game keeps its bakes (impostor atlases, far-field proxies): its fresh start bakes at the first tier's values
            Value fresh_json = jsons[t];
            for (const RenderFeatureKey& k : render_feature_keys()) {
                if (k.apply != ApplyClass::Bake || k.setting.empty()) continue;
                if (const Value* v = jsons[0].find(k.setting)) fresh_json.set(std::string(k.setting), *v);
                else (void)fresh_json.erase(k.setting);
            }
            if (!change_fresh_frames(*dev, qs, fresh_json, keys, project_dir, width, height, frames + 1, fresh[t], fresh_bytes[t], error)) {
                core::emit(core::Severity::Error, "renderer", "quality change: " + sn + " " + tiers[t] + ": " + error);
                return 1;
            }
        }
        const std::vector<std::uint8_t> list = r::recorded_pipelines();
        r::record_pipelines(false);
        // flush the fresh starts' pipelines so the timed device loads from the cache instead of compiling cold
        dev->pipeline_cache_flush();
        // the timed run on a device of its own, so the fresh stills made none of its pipelines
        std::unique_ptr<r::Device> timed_dev = r::create_device(dd);
        ChangeRun timed, imaged;
        if (!timed_dev || !change_run(*timed_dev, qs, jsons, fresh, list, keys, project_dir, width, height, frames, false, timed, error) || !change_run(*dev, qs, jsons, fresh, list, keys, project_dir, width, height, frames, true, imaged, error)) {
            core::emit(core::Severity::Error, "renderer", "quality change: " + sn + ": " + error);
            return 1;
        }
        // the steady frames of the start tier set the median: after four frames of settling
        std::vector<double> steady;
        for (std::size_t i = 4; i < timed.begin[1]; ++i) steady.push_back(timed.frames[i].ms);
        std::sort(steady.begin(), steady.end());
        const double median = steady.empty() ? 0 : steady[steady.size() / 2];
        // the last frame against a fresh start's frame of the same age: the path to a tier leaves no trace
        const bool round_trip = !imaged.frames.empty() && imaged.frames.back().equal;
        Value row(Object{});
        row.set("scene", Value(sn));
        row.set("median_ms", Value(median));
        row.set("round_trip_equal", Value(round_trip));
        Array changes;
        // byte equality is pinned where the references are, on Metal; other backends report it
        const bool equality_gated = dev->capabilities().backend == r::Backend::Metal;
        double start_median = median;  // the tier switched from: the first tier's steady frames, then each block's settled ones
        for (std::size_t t = 1; t < tiers.size(); ++t) {
            double worst = 0;
            std::size_t worst_at = timed.begin[t];
            std::uint64_t after = 0, warm_objects = 0;
            std::int64_t commit = -1, last_unequal = -1, image_commit = -1;
            for (std::size_t i = timed.begin[t]; i < timed.begin[t + 1]; ++i) {
                const ChangeFrame& tf = timed.frames[i];
                const std::int64_t at = static_cast<std::int64_t>(i - timed.begin[t]);
                if (tf.commit) commit = at;
                if (commit >= 0) after += tf.objects;
                else warm_objects += tf.objects;
                if ((commit < 0 || at <= commit + kAfterCommit) && tf.ms > worst) { worst = tf.ms; worst_at = i; }
            }
            // the target's steady frames: from the fifth after the commit to the block's end
            std::vector<double> settled;
            for (std::size_t i = timed.begin[t]; i < timed.begin[t + 1]; ++i)
                if (commit >= 0 && static_cast<std::int64_t>(i - timed.begin[t]) > commit + kAfterCommit) settled.push_back(timed.frames[i].ms);
            std::sort(settled.begin(), settled.end());
            const double target_median = settled.empty() ? 0 : settled[settled.size() / 2];
            // the slower tier's steady frame, half again: this command's reading of the bound
            const double slower = std::max(start_median, target_median);
            for (std::size_t i = imaged.begin[t]; i < imaged.begin[t + 1]; ++i) {
                const std::int64_t at = static_cast<std::int64_t>(i - imaged.begin[t]);
                if (imaged.frames[i].commit) image_commit = at;
                if (!imaged.frames[i].equal) last_unequal = at;
            }
            const std::int64_t block = static_cast<std::int64_t>(imaged.begin[t + 1] - imaged.begin[t]);
            // the frames from the commit until every later frame equals the fresh start's of the same age, whose histories restart too
            const std::int64_t to_fresh = image_commit < 0 || last_unequal == block - 1 ? -1 : std::max<std::int64_t>(0, last_unequal + 1 - image_commit);
            Value sw(Object{});
            sw.set("from", Value(tiers[t - 1]));
            sw.set("to", Value(tiers[t]));
            sw.set("commit_frame", Value(commit));
            sw.set("worst_ms", Value(worst));
            sw.set("start_median_ms", Value(start_median));
            sw.set("worst_over_median", Value(start_median > 0 ? worst / start_median : 0.0));
            sw.set("target_median_ms", Value(target_median));
            sw.set("worst_over_slower_median", Value(slower > 0 ? worst / slower : 0.0));
            sw.set("objects_before_commit", Value(static_cast<std::int64_t>(warm_objects)));
            sw.set("objects_after_commit", Value(static_cast<std::int64_t>(after)));
            sw.set("frames_to_fresh_equal", Value(to_fresh));
            // the texture store after the change against a fresh start at the tier: the limit freed or restored every bound level
            const std::uint64_t switched_bytes = t < timed.texture_bytes.size() ? timed.texture_bytes[t] : 0;
            sw.set("texture_bytes", Value(static_cast<std::int64_t>(switched_bytes)));
            sw.set("fresh_texture_bytes", Value(static_cast<std::int64_t>(fresh_bytes[t])));
            const ChangeFrame& wf = timed.frames[worst_at];
            sw.set("worst_frame", Value(static_cast<std::int64_t>(worst_at - timed.begin[t])));
            sw.set("worst_render_ms", Value(wf.visible_ms));
            sw.set("worst_change_ms", Value(wf.change_ms));
            sw.set("worst_change_gpu_ms", Value(wf.change_gpu_ms));
            std::printf("%s %s -> %s: worst frame %lld after the request, %.2f ms: render and wait %.2f, the change on the CPU %.2f, its GPU work %.2f\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(),
                        static_cast<long long>(worst_at - timed.begin[t]), wf.ms, wf.visible_ms, wf.change_ms, wf.change_gpu_ms);
            // GPU memory by name: what rose from the frame before the request to the block's peak, and what a tier visited before keeps at its end
            if (t < timed.memory_peak.size() && timed.memory_before[t].empty() && t == 1) std::printf("%s: the backend reports no memory by name\n", sn.c_str());
            if (t < timed.memory_peak.size() && !timed.memory_before[t].empty()) {
                const auto diff = [](const std::vector<r::MemoryUse>& now, const std::vector<r::MemoryUse>& then) {
                    std::map<std::string, std::int64_t> d;
                    for (const r::MemoryUse& u : now) d[u.name + (u.deferred ? " (deferred)" : "")] += static_cast<std::int64_t>(u.bytes);
                    for (const r::MemoryUse& u : then) d[u.name + (u.deferred ? " (deferred)" : "")] -= static_cast<std::int64_t>(u.bytes);
                    std::vector<std::pair<std::int64_t, std::string>> v;
                    for (const auto& [n, b] : d) if (b != 0) v.emplace_back(b, n);
                    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
                    return v;
                };
                const auto rise = [&](const std::vector<r::MemoryUse>& now) { return diff(now, timed.memory_before[t]); };
                const double mib = 1024.0 * 1024.0;
                const double before_mib = static_cast<double>(memory_total(timed.memory_before[t])) / mib, peak_mib = static_cast<double>(memory_total(timed.memory_peak[t])) / mib,
                             after_mib = static_cast<double>(memory_total(timed.memory_after[t])) / mib;
                std::string top;
                Array rows_peak;
                for (const auto& [b, n] : rise(timed.memory_peak[t])) {
                    if (rows_peak.size() < 12) { Value e(Object{}); e.set("name", Value(n)); e.set("bytes", Value(b)); rows_peak.emplace_back(std::move(e)); }
                    if (b > 0) top += " " + n + " " + fixed(static_cast<double>(b) / mib, 1) + ",";
                }
                sw.set("gpu_memory_before_mib", Value(before_mib));
                sw.set("gpu_memory_peak_mib", Value(peak_mib));
                sw.set("gpu_memory_after_mib", Value(after_mib));
                sw.set("gpu_memory_rise_at_peak", Value(std::move(rows_peak)));
                // what both tiers hold at once: the peak over the larger of the two settled totals
                const double overlap_mib = std::max(0.0, peak_mib - std::max(before_mib, after_mib));
                sw.set("gpu_memory_overlap_mib", Value(overlap_mib));
                std::printf("%s %s -> %s: both tiers at once %.1f MiB over the larger tier\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), overlap_mib);
                if (require && max_overlap_mib > 0 && overlap_mib > max_overlap_mib) {
                    std::printf("%s %s -> %s: FAILED, both tiers at once %.1f MiB over the bound of %.0f\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), overlap_mib, max_overlap_mib);
                    failed = true;
                }
                // a tier visited before: its end against that visit's end, by name (what the way back keeps)
                for (std::size_t e = 0; e < t; ++e) {
                    if (tiers[e] != tiers[t] || e >= timed.memory_after.size()) continue;
                    const std::vector<r::MemoryUse>& then = e == 0 ? timed.memory_before[1] : timed.memory_after[e];
                    const double kept_mib = (static_cast<double>(memory_total(timed.memory_after[t])) - static_cast<double>(memory_total(then))) / mib;
                    std::string kept;
                    for (const auto& [b, n] : diff(timed.memory_after[t], then)) if (b > 0) kept += " " + n + " " + fixed(static_cast<double>(b) / mib, 1) + ",";
                    sw.set("gpu_memory_kept_mib", Value(kept_mib));
                    std::printf("%s %s -> %s: %.1f MiB more than the earlier %s at the block's end:%s\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), kept_mib, tiers[t].c_str(), kept.empty() ? " none" : kept.substr(0, kept.size() - 1).c_str());
                    if (require && max_overlap_mib > 0 && kept_mib > max_overlap_mib) {
                        std::printf("%s %s -> %s: FAILED, %.1f MiB kept over the bound of %.0f\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), kept_mib, max_overlap_mib);
                        failed = true;
                    }
                    break;
                }
                std::printf("%s %s -> %s: GPU memory %.1f MiB before the request, %.1f at the peak, %.1f at the block's end; rise at the peak in MiB:%s\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), before_mib, peak_mib, after_mib,
                            top.empty() ? " none" : top.substr(0, top.size() - 1).c_str());
            }
            std::string equal;
            for (std::size_t i = imaged.begin[t]; i < imaged.begin[t + 1]; ++i) equal += imaged.frames[i].equal ? '=' : '.';
            sw.set("equal_frames", Value(equal));
            changes.emplace_back(std::move(sw));
            std::printf("%s %s -> %s: commit at frame %lld, worst %.2f ms (medians %.2f and %.2f, %.2fx the slower), %llu objects before the commit, %llu after, equal to a fresh start's frame of the same age %s\n",
                        sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), static_cast<long long>(commit), worst, start_median, target_median, slower > 0 ? worst / slower : 0.0, static_cast<unsigned long long>(warm_objects),
                        static_cast<unsigned long long>(after), to_fresh < 0 ? "never within the run" : ("from " + std::to_string(to_fresh) + " frames after the commit").c_str());
            std::printf("%s %s -> %s: texture bytes %llu, a fresh start's %llu\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), static_cast<unsigned long long>(switched_bytes), static_cast<unsigned long long>(fresh_bytes[t]));
            if (require) {
                // every check that fails says which
                const auto fail = [&](const std::string& why) { std::printf("%s %s -> %s: FAILED, %s\n", sn.c_str(), tiers[t - 1].c_str(), tiers[t].c_str(), why.c_str()); failed = true; };
                if (commit < 0) fail("the change never committed");
                if (after != 0) fail(std::to_string(after) + " shader objects and pipelines after the commit");
                if (equality_gated && to_fresh != 0) {
                    std::string off;
                    for (std::size_t i = imaged.begin[t]; i < imaged.begin[t + 1]; ++i) if (!imaged.frames[i].off.empty()) off = "; the last such frame differs in " + imaged.frames[i].off;
                    fail("a frame after the commit is not a fresh start's of the same age" + off);
                }
                if (switched_bytes != fresh_bytes[t]) fail("texture bytes " + std::to_string(switched_bytes) + ", a fresh start's " + std::to_string(fresh_bytes[t]));
            }
            start_median = target_median;
        }
        const double peak_mib = static_cast<double>(timed.resident_peak - std::min(timed.resident_peak, timed.resident_before)) / (1024.0 * 1024.0);
        row.set("changes", Value(std::move(changes)));
        row.set("resident_rise_mib", Value(peak_mib));
        row.set("requests", Value(static_cast<std::int64_t>(timed.stats.requests)));
        row.set("warm_ms", Value(timed.stats.warm_ms));
        row.set("replayed_on_jobs", Value(static_cast<std::int64_t>(timed.stats.replayed)));
        row.set("hidden_frame_objects", Value(static_cast<std::int64_t>(timed.stats.warm_objects)));
        row.set("textures_rebound", Value(static_cast<std::int64_t>(timed.stats.textures_rebound)));
        row.set("texture_levels_written", Value(static_cast<std::int64_t>(timed.mip.spilled_bytes)));
        row.set("texture_levels_read", Value(static_cast<std::int64_t>(timed.mip.reread_bytes)));
        std::printf("%s: %u textures rebound; left-out levels %llu bytes written to files at bind, %llu read back and written, %llu read again\n", sn.c_str(), timed.stats.textures_rebound,
                    static_cast<unsigned long long>(timed.mip.spilled_bytes), static_cast<unsigned long long>(timed.mip.read_back_bytes), static_cast<unsigned long long>(timed.mip.reread_bytes));
        std::printf("%s: resident memory rises by %.1f MiB at most, %s -> ... -> %s still %s a fresh start's\n", sn.c_str(), peak_mib, tiers.front().c_str(), tiers.back().c_str(), round_trip ? "equals" : "differs from");
        if (require && equality_gated && !round_trip) {
            std::printf("%s: FAILED, the round trip's last frame is not a fresh start's\n", sn.c_str());
            failed = true;
        }
        // lavapipe and llvmpipe hold the device's targets and their compiled code in the process: their own bound
        const bool cpu_device = (dev->capabilities().backend == r::Backend::Vulkan || dev->capabilities().backend == r::Backend::Gles) && dev->capabilities().software;
        const double rise_bound = cpu_device ? max_rise_software_mib : max_rise_mib;
        if (require && rise_bound > 0 && peak_mib > rise_bound) {
            std::printf("%s: FAILED, resident memory rises by %.1f MiB, over %s %.0f\n", sn.c_str(), peak_mib, cpu_device ? "--max-rise-software-mib" : "--max-rise-mib", rise_bound);
            failed = true;
        }
        rows.emplace_back(std::move(row));
    }
    if (!out_dir.empty()) {
        Value doc(Object{});
        doc.set("profile", Value(profile));
        doc.set("size", Value(std::to_string(width) + "x" + std::to_string(height)));
        doc.set("frames", Value(static_cast<std::int64_t>(frames)));
        doc.set("scenes", Value(std::move(rows)));
        if (!platform::write_text(platform::join(out_dir, "change.json"), core::json::write(doc))) { core::emit(core::Severity::Error, "renderer", "quality change: cannot write change.json"); return 1; }
    }
    return failed ? 1 : 0;
}

}  // namespace jage::renderer
