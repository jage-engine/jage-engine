#include "jage/renderer/ambient_occlusion_scene.hpp"
// The depth pyramid and the ground truth ambient occlusion (manual 15, "Depth pyramid" and "Ambient occlusion").
#include "fill_shadow.hpp"
#include <algorithm>
#include <limits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/post.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/depth_pyramid.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace js = jage::core::json;

namespace {
struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };

bool expects_sun_visibility(rn::Renderer& renderer) {
    namespace r = jage::rhi;
    const auto& caps = renderer.device().capabilities();
    return !renderer.low_profile() && !caps.transient_attachments && caps.binding != r::BindingModel::TextureSlots &&
           renderer.depth_pyramid_texture_format() == r::Format::R32Float &&
           renderer.device().supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
}

std::vector<float> random_depth(std::uint32_t w, std::uint32_t h, std::uint32_t seed) {
    std::vector<float> d(static_cast<std::size_t>(w) * h);
    for (float& z : d) { seed = seed * 1664525u + 1013904223u; z = 0.1f + static_cast<float>(seed >> 8) / 16777216.0f * 100.0f; }
    return d;
}

bool parse(const char* text, js::Value& v) { js::ParseError e; return js::parse(text, v, e); }

// A renderer with one acceptance scene and the feature; render() returns the last of `frames` frames as linear floats.
struct AoHarness {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::AoScene scene;
    rn::AmbientOcclusionFeature* feature = nullptr;
    rn::RenderSettings settings;
    std::string error;
    bool ok = false;
    AoHarness(rn::AoSceneKind kind, const rn::AmbientOcclusionSettings& ao, std::uint32_t w = 160, std::uint32_t h = 90) {
        dev = jage::test::try_create_native_device("ao-tests", true);
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_ao_scene(*renderer, world, kind, scene, error)) return;
        auto f = std::make_unique<rn::AmbientOcclusionFeature>(ao);
        feature = f.get();
        renderer->add_feature(std::move(f));
        settings = rn::test_scene_settings();
        settings.width = w; settings.height = h; settings.msaa = 1;
        ok = true;
    }
    rn::Camera& camera() { return *world.get<rn::Camera>(scene.camera); }
    rn::Environment& environment() { return *world.get<rn::Environment>(scene.environment); }
    std::vector<float> render(std::uint32_t debug, bool post, std::uint32_t frames = 1) {
        camera().post_processing = post;
        rn::RenderSettings s = settings;
        s.debug_view = debug;
        std::vector<float> px;
        for (std::uint32_t k = 0; k < frames; ++k) {
            world.advance_tick();
            if (!renderer->render_to_float(world, s, px, error)) return {};
        }
        return px;
    }
    void sun_off() { if (scene.sun.valid()) world.get<rn::Light>(scene.sun)->intensity = 0; }
};
double max_difference(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) return 1e30;
    double m = 0;
    for (std::size_t i = 0; i < a.size(); ++i) m = std::max(m, std::fabs(static_cast<double>(a[i] - b[i])));
    return m;
}
}  // namespace

JAGE_TEST(ao, the_pyramid_halves_rounding_up_and_each_texel_holds_its_cells_min_and_max) {
    const rn::DepthPyramidLayout hd = rn::depth_pyramid_layout(1920, 1080);
    JAGE_CHECK(hd.levels == 12 && hd.level[0].width == 1920 && hd.level[1].width == 960 && hd.level[11].width == 1 && hd.level[11].height == 1);
    JAGE_CHECK(hd.level[0].offset_min == hd.level[0].offset_max && hd.level[1].offset_min != hd.level[1].offset_max);
    std::printf("    1920x1080: %u levels, %zu bytes\n", hd.levels, static_cast<std::size_t>(hd.floats) * 4);
    const std::uint32_t w = 37, h = 23;
    const std::vector<float> depth = random_depth(w, h, 5);
    const std::vector<float> py = rn::depth_pyramid_cpu(depth, w, h);
    const rn::DepthPyramidLayout l = rn::depth_pyramid_layout(w, h);
    JAGE_CHECK(py.size() == l.floats && l.levels == 7);
    for (std::uint32_t level = 0; level < l.levels; ++level) {
        const std::uint32_t span = 1u << level;
        for (std::uint32_t y = 0; y < l.level[level].height; ++y) for (std::uint32_t x = 0; x < l.level[level].width; ++x) {
            float lo = 3e38f, hi = -3e38f;
            for (std::uint32_t yy = y * span; yy < std::min(h, (y + 1) * span); ++yy) for (std::uint32_t xx = x * span; xx < std::min(w, (x + 1) * span); ++xx) {
                lo = std::min(lo, depth[yy * w + xx]); hi = std::max(hi, depth[yy * w + xx]);
            }
            const std::size_t t = rn::depth_pyramid_texel(l.level[level], x, y);
            JAGE_CHECK(py[l.level[level].offset_min + t] == lo && py[l.level[level].offset_max + t] == hi);
        }
    }
}

JAGE_TEST(ao, settings_read_both_names_and_the_forms_follow_the_profiles) {
    js::Value v;
    std::string error;
    rn::AmbientOcclusionSettings s;
    JAGE_CHECK(parse(R"({"Intensity": 1.5, "Radius": 0.3, "Falloff": 60, "Downsample": true})", v) && rn::ambient_occlusion_settings_from_json(v, s, error));
    JAGE_CHECK(s.intensity == 1.5f && std::fabs(s.radius - 0.3f) < 1e-6f && std::fabs(s.max_distance - 60) < 1e-4f && s.max_form == rn::AmbientOcclusionForm::Half);
    JAGE_CHECK(parse(R"({"Intensity": 3, "intensity": 0.75})", v) && rn::ambient_occlusion_settings_from_json(v, s, error) && s.intensity == 0.75f);
    rn::AmbientOcclusionSettings t;
    t.intensity = 1.4f; t.radius = 0.8f; t.falloff = 0.3f; t.temporal = false; t.max_form = rn::AmbientOcclusionForm::Half;
    rn::AmbientOcclusionSettings back;
    JAGE_CHECK(rn::ambient_occlusion_settings_from_json(rn::ambient_occlusion_settings_to_json(t), back, error));
    JAGE_CHECK(back.intensity == t.intensity && back.radius == t.radius && back.falloff == t.falloff && !back.temporal && back.max_form == t.max_form);
    JAGE_CHECK(parse(R"({"radius": "far"})", v) && !rn::ambient_occlusion_settings_from_json(v, s, error) && error == "radius");
    for (const char* type : {"AmbientOcclusion", "ScreenSpaceAmbientOcclusion"}) {
        js::Value d;
        JAGE_CHECK(parse((std::string(R"({"type": ")") + type + R"(", "settings": {"radius": 0.5}})").c_str(), d));
        const std::unique_ptr<rn::RendererFeature> f = rn::make_feature(d, "", error);
        JAGE_CHECK(f != nullptr && f->name() == "Ambient Occlusion");
    }
    auto form_of = [](const char* profile) {
        rn::RenderSettings rs;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_profile_defaults(profile), rs, issues);
        return rs.ambient_occlusion;
    };
    JAGE_CHECK(rn::RenderSettings{}.ambient_occlusion == rn::AmbientOcclusionForm::Full);
    // the deck takes tier low; the half form is the medium tier's
    JAGE_CHECK(form_of("low") == rn::AmbientOcclusionForm::Off && form_of("deck") == rn::AmbientOcclusionForm::Off && form_of("desktop") == rn::AmbientOcclusionForm::Full);
    rn::RenderSettings medium;
    std::vector<std::string> medium_issues;
    rn::render_settings_from_json(rn::quality_preset("medium"), medium, medium_issues);
    JAGE_CHECK(medium_issues.empty() && medium.ambient_occlusion == rn::AmbientOcclusionForm::Half);
    rn::RenderSettings phone;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::renderer_family_defaults("mobile"), phone, issues);
    JAGE_CHECK(phone.ambient_occlusion == rn::AmbientOcclusionForm::Off);
    JAGE_CHECK(rn::ambient_occlusion_budget(rn::AmbientOcclusionForm::Off).slices == 0 && rn::ambient_occlusion_budget(rn::AmbientOcclusionForm::Half).divider == 2);
    JAGE_CHECK(rn::ambient_occlusion_multi_bounce(1, 0.8f) == 1 && rn::ambient_occlusion_multi_bounce(0.5f, 0.8f) > 0.5f && std::fabs(rn::ambient_occlusion_multi_bounce(0.5f, 0) - 0.5f) < 1e-6f);
}

// The device's own pyramid against its CPU build: the buffer bit for bit, the texture chain within the relative error of its format.
bool pyramid_equals_cpu(rn::Renderer& renderer, const std::vector<float>& depth, std::uint32_t w, std::uint32_t h) {
    std::vector<float> gpu;
    std::string error;
    if (!renderer.depth_pyramid_uses_texture()) {
        const bool read = renderer.read_depth_pyramid(depth, w, h, gpu, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        return read && gpu == rn::depth_pyramid_cpu(depth, w, h);
    }
    rn::DepthPyramidLayout layout;
    const bool read = renderer.read_depth_pyramid_texture(depth, w, h, gpu, layout, error);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const std::vector<float> cpu = rn::depth_pyramid_texture_cpu(depth, w, h);
    if (!read || gpu.size() != cpu.size() || layout.levels != rn::depth_pyramid_texture_layout(w, h).levels) return false;
    const bool half = renderer.depth_pyramid_texture_format() == jage::rhi::Format::R16Float;
    const double bound = half ? 2e-3 : 1e-5;
    double worst = 0;
    for (std::size_t i = 0; i < cpu.size(); ++i) {
        const double c = static_cast<double>(cpu[i]), g = static_cast<double>(gpu[i]);
        if (half && c > 65504.0) worst = std::max(worst, g >= 65504.0 ? 0.0 : 1.0);  // beyond a half float: its largest value or infinity
        else worst = std::max(worst, std::fabs(g - c) / std::max(std::fabs(c), 1e-6));
    }
    if (worst >= bound) std::printf("    %ux%u: texture pyramid relative error %.3g, bound %.3g\n", w, h, worst, bound);
    return worst < bound;
}

JAGE_TEST(aogpu, the_gpu_pyramid_equals_the_cpu_build_at_odd_sizes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    std::printf("    form: %s\n", renderer.depth_pyramid_uses_texture() ? "texture mip chain by fragment passes" : "storage buffer by compute");
    const std::uint32_t sizes[][2] = {{1, 1}, {37, 23}, {320, 180}, {641, 359}, {4097, 1}};
    for (const auto& size : sizes) JAGE_CHECK(pyramid_equals_cpu(renderer, random_depth(size[0], size[1], size[0] * 31 + size[1]), size[0], size[1]));
    // cells of the largest finite depth: the GPU's sentinel is the CPU's
    std::vector<float> top = random_depth(40, 24, 9);
    for (std::size_t i = 0; i < top.size(); i += 3) top[i] = std::numeric_limits<float>::max();
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) top[y * 40 + x] = std::numeric_limits<float>::max();
    JAGE_CHECK(pyramid_equals_cpu(renderer, top, 40, 24));
}

// `jage ao pyramid` checks the pyramid in the form its device builds.
JAGE_TEST(aogpu, the_pyramid_command_checks_the_form_its_device_builds) {
    if (!jage::test::require_native_backend("ambient occlusion")) return;
    const jage::core::Command* cmd = jage::core::find_command("ao");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view args[] = {"pyramid", "--size", "37x23"};
    JAGE_CHECK(jage::core::run_command(*cmd, args) == 0);
}

JAGE_TEST(aogpu, off_records_no_prepass_no_pyramid_and_draws_the_image_without_the_feature) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::AoScene scene;
    JAGE_CHECK(rn::build_ao_scene(renderer, world, rn::AoSceneKind::Contact, scene, error));
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 160; s.height = 90; s.msaa = 1;
    std::vector<std::uint8_t> bare, off, on;
    JAGE_CHECK(renderer.render_to_image(world, s, bare, error) && !renderer.stats().depth_pyramid);
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
    JAGE_CHECK(renderer.render_to_image(world, s, on, error) && renderer.stats().depth_normals && renderer.stats().depth_pyramid && renderer.stats().depth_pyramid_bytes > 0);
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    JAGE_CHECK(renderer.render_to_image(world, s, off, error));
    const rn::RenderStats st = renderer.stats();
    JAGE_CHECK(!st.depth_normals && !st.depth_pyramid && st.depth_pyramid_bytes == 0 && st.ambient_occlusion == rn::AmbientOcclusionForm::Off);
    JAGE_CHECK(off == bare && on != bare);
}

// The pixels where the sun's pass and the search in the forward shader part: all of them, and those more than `beyond` outside the search's values at the pixel and the eight around it.
struct ShadowStrays { std::size_t apart = 0, outside = 0; };
static ShadowStrays shadow_strays(const char* label, std::size_t width, const std::vector<float>& searched, const std::vector<float>& resolved, double allowed, double beyond) {
    ShadowStrays r;
    const std::size_t height = searched.size() / (4 * width);
    for (std::size_t y = 0; y < height; ++y) for (std::size_t x = 0; x < width; ++x) {
        bool apart = false, outside = false;
        for (std::size_t c = 0; c < 3; ++c) {
            const std::size_t at = 4 * (y * width + x) + c;
            const double value = static_cast<double>(resolved[at]);
            if (std::fabs(static_cast<double>(searched[at]) - value) <= allowed) continue;
            apart = true;
            double low = static_cast<double>(searched[at]), high = low;
            for (std::size_t j = y > 0 ? y - 1 : 0; j <= std::min(y + 1, height - 1); ++j) for (std::size_t i = x > 0 ? x - 1 : 0; i <= std::min(x + 1, width - 1); ++i) {
                const double around = static_cast<double>(searched[4 * (j * width + i) + c]);
                low = std::min(low, around); high = std::max(high, around);
            }
            if (value < low - beyond || value > high + beyond) {
                if (!outside && r.outside < 4) std::printf("    %s: (%zu,%zu) channel %zu holds %.7f, the search around it %.7f to %.7f\n", label, x, y, c, value, low, high);
                outside = true;
            }
        }
        r.apart += apart ? 1u : 0u;
        r.outside += outside ? 1u : 0u;
    }
    std::printf("    %s: %zu of %zu pixels apart, %zu outside the values around them\n", label, r.apart, width * height, r.outside);
    return r;
}

JAGE_TEST(aogpu, direct_light_is_not_darkened) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::AoScene scene;
    JAGE_CHECK(rn::build_ao_scene(renderer, world, rn::AoSceneKind::Contact, scene, error));
    // the sun alone: no ambient and no reflections, so everything the occlusion may touch is zero
    rn::Environment* env = world.get<rn::Environment>(scene.environment);
    JAGE_CHECK(env != nullptr);
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->reflection_intensity = 0;
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 160; s.height = 90; s.msaa = 1;
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false; ao.intensity = 3;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
    std::vector<float> on, off, searched;
    s.sun_visibility = false;
    JAGE_CHECK(renderer.render_to_float(world, s, searched, error) && !renderer.stats().sun_visibility);
    s.sun_visibility = true;
    JAGE_CHECK(renderer.render_to_float(world, s, on, error) && renderer.stats().depth_pyramid);
    const bool resolved = renderer.stats().sun_visibility;
    JAGE_CHECK(resolved == expects_sun_visibility(renderer));
    const double search_error = rn::fill_test::shadow_difference("direct search / pass", s.width, searched, on);
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    JAGE_CHECK(renderer.render_to_float(world, s, off, error));
    JAGE_CHECK(renderer.stats().sun_visibility == resolved);
    const double worst = rn::fill_test::shadow_difference("direct AO / no AO", s.width, on, off);
    double lit = 0;
    for (float value : off) lit = std::max(lit, static_cast<double>(value));
    std::printf("    largest change %.6f of a brightest channel %.3f\n", worst, lit);
    JAGE_CHECK(lit > 0.05 && worst <= lit * 1e-4);
    const ShadowStrays strays = shadow_strays("direct search / pass", s.width, searched, on, lit * 2e-3, lit * 2e-2);
    JAGE_CHECK(std::isfinite(search_error) && strays.outside == 0 && strays.apart * 100 <= searched.size() / 4);
}

JAGE_TEST(aogpu, the_scenes_match_the_ray_traced_reference_without_halos_and_hold_still_over_frames) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    // the bound on the error where the reference occludes, as a share of that error without occlusion
    struct Bound { rn::AoSceneKind kind; double share; };
    const Bound bounds[] = {{rn::AoSceneKind::Room, 0.6}, {rn::AoSceneKind::Corner, 0.35}, {rn::AoSceneKind::Contact, 0.5}, {rn::AoSceneKind::Foliage, 0.6}};
    for (const Bound& b : bounds) for (const auto form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::AoScene scene;
        JAGE_CHECK(rn::build_ao_scene(renderer, world, b.kind, scene, error));
        rn::AmbientOcclusionSettings ao;
        ao.radius = 0.6f;
        auto feature = std::make_unique<rn::AmbientOcclusionFeature>(ao);
        rn::AmbientOcclusionFeature& f = *feature;
        renderer.add_feature(std::move(feature));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 384; s.height = 216; s.msaa = 1; s.ambient_occlusion = form;
        rn::AoMeasure m;
        std::vector<float> buffer;
        JAGE_CHECK(rn::measure_ao_scene(renderer, world, scene, f, s, 64, 4, 12, m, buffer, error));
        JAGE_CHECK(m.form == form);
        std::printf("    %s %s: MAE %.4f (none %.4f) over %zu pixels, where occluded %.4f (none %.4f) over %zu, frame change mean %.4f p95 %.4f\n",
                    std::string(rn::ambient_occlusion_form_name(m.form)).c_str(), std::string(rn::ao_scene_kind_name(b.kind)).c_str(), m.mae,
                    m.mae_without, m.compared, m.mae_occluded, m.mae_occluded_without, m.occluded, m.frame_change_mean, m.frame_change_p95);
        JAGE_CHECK(m.compared > 1000 && m.occluded > 50 && m.mae < m.mae_without && m.mae_occluded < b.share * m.mae_occluded_without && m.frame_change_p95 < 0.015);
        if (b.kind == rn::AoSceneKind::Contact) {
            std::printf("    halo %.4f over %zu pixels beside the post, %.4f elsewhere on the wall\n", m.halo, m.halo_pixels, m.halo_reference);
            JAGE_CHECK(m.halo_pixels > 30 && m.halo - m.halo_reference < 0.03);
            // one frame without history keeps its noise fixed: the history moves less along the path and is no further from the reference
            f.settings().temporal = false;
            rn::AoMeasure raw;
            JAGE_CHECK(rn::measure_ao_scene(renderer, world, scene, f, s, 64, 4, 12, raw, buffer, error));
            std::printf("    without history: MAE %.4f, frame change mean %.4f p95 %.4f\n", raw.mae, raw.frame_change_mean, raw.frame_change_p95);
            JAGE_CHECK(m.frame_change_p95 <= raw.frame_change_p95 * 0.75 && m.mae <= raw.mae * 1.1 + 0.001);
        }
    }
}

JAGE_TEST(ao, a_thin_bar_covers_only_its_own_angle_even_inside_its_footprint) {
    rn::AoScene scene;
    JAGE_CHECK(rn::parse_ao_scene_kind("thin", scene.kind) && rn::ao_scene_kind_name(scene.kind) == "thin");
    scene.shapes.push_back({rn::Mat4::trs({0, 0, -2.05f}, {}, {8, 8, 0.1f}), false, 1});
    scene.shapes.push_back({rn::Mat4::trs({0, 0, -1.895f}, {}, {0.01f, 2, 0.01f}), false, 2});
    const auto camera = rn::Mat4::trs({2, 0, 0}, rn::quat_from_euler_degrees(0, 45, 0), {1, 1, 1});
    rn::AmbientOcclusionSettings ao;
    ao.radius = 0.6f;
    const auto near_bar = rn::ao_reference(scene, {}, camera, 1, 1, ao, 4096, 1);
    JAGE_CHECK(near_bar.shape[0] == 1 && near_bar.footprint.size() == 1 && near_bar.footprint[0] == 2);
    // A long strip 10 mm wide at 100 mm covers about sin(atan(5/100)) of the cosine-weighted hemisphere.
    JAGE_CHECK(near_bar.visibility[0] > 0.94f && near_bar.visibility[0] < 0.96f);
    scene.shapes[1].world = rn::Mat4::trs({0, 0, -0.995f}, {}, {0.01f, 2, 0.01f});
    const auto far_bar = rn::ao_reference(scene, {}, camera, 1, 1, ao, 64, 1);
    JAGE_CHECK(far_bar.shape[0] == 1 && far_bar.footprint.size() == 1 && far_bar.footprint[0] == 2 && far_bar.visibility[0] == 1);
}

JAGE_TEST(aogpu, thin_measures_each_receiver_and_the_leaves_at_rest_and_in_a_turn) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.radius = 0.6f;
    AoHarness h(rn::AoSceneKind::Thin, ao, 384, 216);
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    for (const auto form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        h.settings.ambient_occlusion = form;
        rn::AoMeasure m;
        std::vector<float> buffer;
        JAGE_CHECK(rn::measure_ao_scene(*h.renderer, h.world, h.scene, *h.feature, h.settings, 128, 1, 4, m, buffer, h.error));
        JAGE_CHECK(m.form == form && m.thin.size() == 87);
        for (std::uint32_t frame = 0; frame <= 4; frame += 2) {
            std::size_t behind = 0, beside = 0, leaves = 0;
            for (const auto& row : m.thin) {
                if (row.frame != frame) continue;
                JAGE_CHECK(row.pixels > 0 && row.peak_x < h.settings.width && row.peak_y < h.settings.height);
                JAGE_CHECK(row.mean >= -1 && row.mean <= row.peak + 1e-9 && row.peak <= 1);
                std::printf("    %s frame %u %s %s mean %+.5f peak %+.5f at %u,%u\n", std::string(rn::ambient_occlusion_form_name(form)).c_str(), frame,
                            std::string(row.subject).c_str(), std::string(row.region).c_str(), row.mean, row.peak, row.peak_x, row.peak_y);
                if (row.region == "behind" || row.region == "beside") JAGE_CHECK(row.mean <= 0.03);
                if (row.region == "behind") ++behind;
                if (row.region == "beside") ++beside;
                if (row.region == "on" && row.subject == "leaves-10m") ++leaves;
            }
            JAGE_CHECK(behind == 14 && beside == 14 && leaves == 1);
        }
        // Hold the geometry and the noise fixed and let the depth span reach the radius.
        auto deep = h.settings;
        std::vector<std::string> issues;
        rn::render_settings_from_json(js::Value(js::Object{{"ao_thickness", js::Value(3.0)}}), deep, issues);
        rn::AoMeasure thick;
        JAGE_CHECK(issues.empty() && rn::measure_ao_scene(*h.renderer, h.world, h.scene, *h.feature, deep, 128, 1, 0, thick, buffer, h.error));
        double gain = 0;
        for (const auto& a : m.thin) if (a.frame == 0 && a.region == "behind") {
            for (const auto& b : thick.thin) if (b.subject == a.subject && b.region == a.region) gain = std::max(gain, b.mean - a.mean);
        }
        JAGE_CHECK(thick.form == form && thick.thin.size() == 29 && gain > 0.005);
    }
}

// a face one or two pixels high has no occlusion texel of its own: it stays as open as it is, at every form, at rest and in motion
JAGE_TEST(aogpu, a_face_as_thin_as_a_pixel_takes_no_other_surfaces_occlusion) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    for (const rn::AoSceneKind kind : {rn::AoSceneKind::Ledge, rn::AoSceneKind::Room}) for (const rn::AmbientOcclusionForm form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        rn::Renderer renderer(*dev);
        std::string error;
        jage::ecs::World world;
        rn::AoScene scene;
        JAGE_CHECK(renderer.init(error) && rn::build_ao_scene(renderer, world, kind, scene, error));
        rn::AmbientOcclusionSettings ao;
        ao.radius = 0.6f;
        auto feature = std::make_unique<rn::AmbientOcclusionFeature>(ao);
        rn::AmbientOcclusionFeature& f = *feature;
        renderer.add_feature(std::move(feature));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 384; s.height = 216; s.msaa = 1; s.ambient_occlusion = form;
        rn::AoMeasure m;
        std::vector<float> buffer;
        JAGE_CHECK(rn::measure_ao_scene(renderer, world, scene, f, s, 32, 1, 12, m, buffer, error));
        std::printf("    %s, form %s: %zu of %zu open pixels darkened at rest, %zu in motion; where occluded %.4f (none %.4f)\n", std::string(rn::ao_scene_kind_name(kind)).c_str(),
                    std::string(rn::ambient_occlusion_form_name(form)).c_str(), m.dashes, m.open, m.dashes_moving, m.mae_occluded, m.mae_occluded_without);
        const bool room = kind == rn::AoSceneKind::Room;
        JAGE_CHECK(m.form == form && m.open > (room ? 5000u : 20000u) && m.dashes <= (room ? 8u : 0u) && m.dashes_moving <= (room ? 215u : 8u));
        JAGE_CHECK(m.mae_occluded < 0.5 * m.mae_occluded_without);
    }
}

// four samples a pixel, one occlusion texel: each face an edge shows keeps the occlusion it has beside the edge
JAGE_TEST(aogpu, an_edge_at_four_samples_takes_its_own_faces_occlusion) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    constexpr int kW = 384, kH = 216, kFine = 4;
    const auto draw = [&](rn::AoSceneKind kind, rn::AmbientOcclusionForm form, int scale, std::uint32_t samples, std::vector<float>& px) {
        rn::Renderer renderer(*dev);
        std::string error;
        jage::ecs::World world;
        rn::AoScene scene;
        bool ok = renderer.init(error) && rn::build_ao_scene(renderer, world, kind, scene, error);
        if (ok) {
            rn::AmbientOcclusionSettings ao;
            ao.radius = 0.6f;
            renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
            world.get<rn::Camera>(scene.camera)->msaa = samples;
            if (rn::Light* sun = world.get<rn::Light>(scene.sun)) sun->layers = 0;  // the light the occlusion turns, alone
            rn::RenderSettings s = rn::test_scene_settings();
            s.display_transform = rn::TonemappingMode::None;  // the samples mix in the scene's light, which a curve would bend
            s.width = static_cast<std::uint32_t>(kW * scale); s.height = static_cast<std::uint32_t>(kH * scale); s.msaa = samples; s.ambient_occlusion = form;
            for (int frame = 0; ok && frame < 12; ++frame) { world.advance_tick(); ok = renderer.render_to_float(world, s, px, error); }
        }
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok && px.size() == static_cast<std::size_t>(kW * scale) * static_cast<std::size_t>(kH * scale) * 4;
    };
    const auto light = [](const std::vector<float>& px, int width, int x, int y) { return px[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4 + 1]; };
    for (const rn::AoSceneKind kind : {rn::AoSceneKind::Ledge, rn::AoSceneKind::Room}) {
        std::vector<float> open_one, open_four, fine;
        JAGE_CHECK(draw(kind, rn::AmbientOcclusionForm::Off, 1, 1, open_one) && draw(kind, rn::AmbientOcclusionForm::Off, 1, 4, open_four) && draw(kind, rn::AmbientOcclusionForm::Off, kFine, 1, fine));
        for (const rn::AmbientOcclusionForm form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
            std::vector<float> one, four;
            JAGE_CHECK(draw(kind, form, 1, 1, one) && draw(kind, form, 1, 4, four));
            if (open_one.empty() || open_four.empty() || fine.empty() || one.empty() || four.empty()) return;
            const auto share = [&](const std::vector<float>& on, const std::vector<float>& off, int x, int y) { const float all = light(off, kW, x, y); return all > 0 ? light(on, kW, x, y) / all : 1.0f; };
            std::size_t edges = 0, dark = 0;
            double sum = 0;
            for (int y = 1; y + 1 < kH; ++y) for (int x = 1; x + 1 < kW; ++x) {
                float least = 1e9f, most = 0;
                for (int j = y - 1; j <= y + 1; ++j) for (int i = x - 1; i <= x + 1; ++i) { const float v = share(one, open_one, i, j); least = std::min(least, v); most = std::max(most, v); }
                if (most - least < 0.2f) continue;
                // each sixteenth of the pixel is the face of the nearest pixel around it that has its light, and takes that pixel's share
                float lit = 0, all = 0;
                bool known = true;
                for (int b = 0; b < kFine && known; ++b) for (int a = 0; a < kFine && known; ++a) {
                    const float here = light(fine, kW * kFine, x * kFine + a, y * kFine + b), u = (static_cast<float>(a) + 0.5f) / kFine - 0.5f, v = (static_cast<float>(b) + 0.5f) / kFine - 0.5f;
                    float nearest = 1e9f, own = 0;
                    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
                        const float away = (static_cast<float>(i) - u) * (static_cast<float>(i) - u) + (static_cast<float>(j) - v) * (static_cast<float>(j) - v);
                        if (std::abs(light(open_one, kW, x + i, y + j) - here) <= 0.04f * here && away < nearest) { nearest = away; own = share(one, open_one, x + i, y + j); }
                    }
                    known = nearest < 1e9f;
                    lit += here * own; all += here;
                }
                if (!known || all <= 0) continue;
                const float off = share(four, open_four, x, y) - lit / all;
                ++edges; sum += static_cast<double>(std::abs(off)); dark += off < -0.2f ? 1u : 0u;
            }
            const double mean = sum / static_cast<double>(std::max<std::size_t>(edges, 1));
            std::printf("    %s, form %s: %zu pixels at an edge, %.4f off their faces' occlusion, %zu darker by 0.2\n", std::string(rn::ao_scene_kind_name(kind)).c_str(),
                        std::string(rn::ambient_occlusion_form_name(form)).c_str(), edges, mean, dark);
            JAGE_CHECK(edges > 500 && mean < 0.02);
        }
    }
}

JAGE_TEST(aogpu, the_floor_in_a_three_centimetre_gap_keeps_its_share_of_the_sky) {
    auto dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    rn::AoScene scene;
    const auto cube = renderer.meshes().add_primitive("gap/cube", rn::make_cube(1));
    rn::GpuMaterial grey;
    grey.sampler = renderer.textures().sampler();
    const auto material = renderer.materials().add("gap/grey", grey, "Lit", false, false);
    const jage::schema::Vec3 boxes[][2] = {{{0, -0.05f, 0}, {4, 0.1f, 4}}, {{-0.065f, 0.045f, 0}, {0.1f, 0.09f, 0.23f}}, {{0.065f, 0.045f, 0}, {0.1f, 0.09f, 0.23f}}};
    std::uint64_t id = 361200;
    for (const auto& b : boxes) {
        const auto e = world.create(std::vector<jage::ecs::TypeId>{jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()});
        auto& transform = *world.get<jage::scene::Transform>(e);
        transform.position = b[0]; transform.scale = b[1];
        auto& mesh = *world.get<rn::MeshRenderer>(e);
        mesh.mesh.id = id++; mesh.material.id = id++;
        renderer.bind_mesh(mesh.mesh.id, cube);
        renderer.bind_material(mesh.material.id, material);
        scene.shapes.push_back({rn::Mat4::trs(b[0], {}, b[1]), false, static_cast<std::uint32_t>(scene.shapes.size() + 1)});
    }
    scene.camera = world.create(std::vector<jage::ecs::TypeId>{jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()});
    auto& eye = *world.get<jage::scene::Transform>(scene.camera);
    eye.position = {0, 1.7207293f, 2.457456f};
    eye.rotation = rn::quat_from_euler_degrees(-35, 0, 0);
    auto& cam = *world.get<rn::Camera>(scene.camera);
    cam.fov = 15; cam.near_plane = 0.05f; cam.far_plane = 10; cam.msaa = 1; cam.main = true; cam.post_processing = false;
    rn::AmbientOcclusionSettings ao;
    ao.radius = 0.6f;
    auto feature = std::make_unique<rn::AmbientOcclusionFeature>(ao);
    auto& f = *feature;
    renderer.add_feature(std::move(feature));
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 224; s.height = 192; s.msaa = 1; s.debug_view = 9;
    const auto ref = rn::ao_reference(scene, cam, rn::Mat4::trs(eye.position, eye.rotation, {1, 1, 1}), s.width, s.height, ao, 256, 1);
    // The middle four columns of the seven-pixel gap, clear of either silhouette.
    const auto gap = [&](const std::vector<float>& pixels, std::size_t channels) {
        double sum = 0;
        for (std::size_t y = 86; y < 106; ++y) for (std::size_t x = 110; x < 114; ++x) {
            const std::size_t i = y * s.width + x;
            JAGE_CHECK(ref.shape[i] == 1);
            sum += static_cast<double>(pixels[i * channels]);
        }
        return sum / 80.0;
    };
    const double truth = gap(ref.visibility, 1);
    JAGE_CHECK(truth > 0.05 && truth < 0.6);
    for (const auto form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        rn::RenderSettings view = s;
        view.ambient_occlusion = form;
        std::vector<float> pixels;
        const auto draw = [&]() {
            for (std::uint32_t k = 0; k < f.still_frames(); ++k) {
                world.advance_tick();
                if (!renderer.render_to_float(world, view, pixels, error)) return false;
                if (k == 0) JAGE_CHECK(!f.history_used());
            }
            return f.history_used() && f.form() == form && pixels.size() >= s.width * s.height * 4;
        };
        const bool ok = draw();
        JAGE_CHECK(ok);
        if (!ok) return;
        const double seen = gap(pixels, 4);
        std::vector<std::string> issues;
        rn::render_settings_from_json(js::Value(js::Object{{"ao_thickness", js::Value(0.005)}}), view, issues);
        const bool changed = draw();
        JAGE_CHECK(issues.empty() && changed);
        if (!changed) return;
        const double thin = gap(pixels, 4);
        std::printf("    gap %s: rays %.4f, default %.4f, signed %+.4f, 5 mm %.4f\n", std::string(rn::ambient_occlusion_form_name(form)).c_str(), truth, seen, truth - seen, thin);
        JAGE_CHECK(truth - seen <= 0.03 && seen - truth < 0.12 && thin > seen + 0.02);
    }
}

// a cavity as small as a mouth under an even sky, drawn with a new game's own project.json: its back keeps the light its opening lets in
JAGE_TEST(aogpu, a_new_game_lights_a_mouth_sized_cavity_by_the_sky_its_opening_shows) {
    std::string text, error;
    js::Value project;
    JAGE_CHECK(jage::platform::read_text(JAGE_SOURCE_ROOT "/templates/game/project.json", text) && parse(text.c_str(), project));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    const js::Value* all = project.find("settings");
    const js::Value* own = all != nullptr ? all->find("renderer") : nullptr;
    rn::RenderSettings s = rn::test_scene_settings();
    std::vector<std::string> issues;
    JAGE_CHECK(rn::apply_renderer_json(renderer, own != nullptr ? *own : js::Value(js::Object{}), "", s, issues) && issues.empty());
    s.width = 384; s.height = 216; s.msaa = 1;

    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    rn::AoScene scene;
    const auto place = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, jage::ecs::TypeId with) {
        const jage::ecs::Entity e = world.create(std::vector<jage::ecs::TypeId>{jage::ecs::type_id<jage::scene::Transform>(), with});
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = pos; t->scale = scale;
        return e;
    };
    const std::uint32_t cube = renderer.meshes().add_primitive("cavity/cube", rn::make_cube(1));
    rn::GpuMaterial grey;
    grey.sampler = renderer.textures().sampler();
    grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.5f;
    grey.smoothness = 0;
    const std::uint32_t material = renderer.materials().add("cavity/grey", grey, "Lit", false, false);
    // 4 cm wide, 2.5 cm high and 4 cm deep, open towards the camera; the back is shape 1, the walls' fronts lie in the open
    const jage::schema::Vec3 boxes[][2] = {{{0, 0, -0.055f}, {0.10f, 0.085f, 0.03f}}, {{0, 0.0275f, -0.02f}, {0.10f, 0.03f, 0.04f}}, {{0, -0.0275f, -0.02f}, {0.10f, 0.03f, 0.04f}},
                                           {{-0.035f, 0, -0.02f}, {0.03f, 0.025f, 0.04f}}, {{0.035f, 0, -0.02f}, {0.03f, 0.025f, 0.04f}}};
    std::uint64_t id = 361100;
    for (const auto& b : boxes) {
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(place(b[0], b[1], jage::ecs::type_id<rn::MeshRenderer>()));
        mr->mesh.id = id++; mr->material.id = id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, material);
        scene.shapes.push_back(rn::AoShape{rn::Mat4::trs(b[0], {}, b[1]), false, static_cast<std::uint32_t>(scene.shapes.size() + 1)});
    }
    rn::Environment* env = world.get<rn::Environment>(place({}, {1, 1, 1}, jage::ecs::type_id<rn::Environment>()));
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0.0003f, 0.0003f, 0.0003f, 1};
    env->reflection_intensity = 0;
    const jage::schema::Vec3 eye{0, 0, 0.3f};
    scene.camera = place(eye, {1, 1, 1}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* cam = world.get<rn::Camera>(scene.camera);
    cam->fov = 25; cam->near_plane = 0.01f; cam->far_plane = 100; cam->msaa = 1; cam->main = true;
    cam->post_processing = false; cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 5;

    const auto draw = [&](std::uint32_t view, std::vector<float>& px) {
        rn::RenderSettings v = s;
        v.debug_view = view;
        for (int k = 0; k < 33; ++k) {
            world.advance_tick();
            if (!renderer.render_to_float(world, v, px, error)) return false;
        }
        return true;
    };
    std::vector<float> seen, lit;
    JAGE_CHECK(draw(9, seen) && draw(0, lit));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const std::uint32_t stride = 2;
    const rn::AoReference ref = rn::ao_reference(scene, *world.get<rn::Camera>(scene.camera), rn::Mat4::trs(eye, {}, {1, 1, 1}), s.width, s.height, rn::AmbientOcclusionSettings{}, 128, stride);
    double truth = 0, screen = 0, back = 0, front = 0;
    std::size_t inside = 0, outside = 0;
    for (std::uint32_t y = 1; y + 1 < ref.height; ++y) for (std::uint32_t x = 1; x + 1 < ref.width; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * ref.width + x, px = (static_cast<std::size_t>(y * stride) * s.width + x * stride) * 4;
        if (ref.shape[i] == 1 && ref.shape[i - 1] == 1 && ref.shape[i + 1] == 1 && ref.shape[i - ref.width] == 1 && ref.shape[i + ref.width] == 1) {
            truth += static_cast<double>(ref.visibility[i]); screen += static_cast<double>(seen[px]); back += static_cast<double>(lit[px]); ++inside;
        } else if (ref.shape[i] > 1 && ref.visibility[i] > 0.99f) {
            front += static_cast<double>(lit[px]); ++outside;
        }
    }
    JAGE_CHECK(inside > 100 && outside > 100 && front > 0);
    if (inside == 0 || outside == 0 || front <= 0) return;
    truth /= static_cast<double>(inside); screen /= static_cast<double>(inside);
    const double share = back / static_cast<double>(inside) / (front / static_cast<double>(outside));
    std::printf("    the back sees %.3f of the sky by rays and %.3f on screen, and is lit by %.3f of the open front\n", truth, screen, share);
    JAGE_CHECK(truth < 0.4 && std::fabs(screen - truth) < 0.4 * (1 - truth) && share < 0.65);
}

JAGE_TEST(ao, out_of_range_settings_clamp_and_the_leaf_cut_out_repeats_with_its_texture) {
    js::Value v;
    std::string error;
    rn::AmbientOcclusionSettings s;
    JAGE_CHECK(parse(R"({"radius": 1e300, "max_distance": 1e300, "intensity": -5, "Falloff": 1e300})", v) && rn::ambient_occlusion_settings_from_json(v, s, error));
    JAGE_CHECK(s.radius == 1000.0f && s.max_distance == 1.0e7f && s.intensity == 0.0f);
    JAGE_CHECK(rn::depth_pyramid_layout(40000, 8).levels == 0 && rn::depth_pyramid_layout(32768, 1).levels == 16);
    for (double u = 0.03; u < 1.0; u += 0.11) for (double w = 0.05; w < 1.0; w += 0.13)
        JAGE_CHECK(rn::ao_leaf_opaque(u, w) == rn::ao_leaf_opaque(u + 1.0, w) && rn::ao_leaf_opaque(u, w) == rn::ao_leaf_opaque(u + 3.0, w + 2.0));
}

JAGE_TEST(aogpu, the_census_asks_the_pyramid_and_every_stage_with_the_form_off) {
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    Jobs jobs;
    AoHarness h(rn::AoSceneKind::Contact, {});
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    const jage::test::TempDir log_tmp_1("ao-census");
    const std::string log = log_tmp_1.child("file.txt");
    sh::set_request_log(log);
    rn::RenderSettings off = h.settings;
    off.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    rn::ShaderCensus census;
    (void)h.renderer->census(off, census);
    sh::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    (void)p::remove_file(log);
    // the pyramid's build in the device's form: the compute entries, or the fragment passes of the texture chain
    const bool chain = h.renderer->depth_pyramid_uses_texture();
    for (const char* entry : {chain ? "depth_pyramid_fragment.slang\tfsCopyLevel0\t" : "depth_pyramid_build.slang\tcsFromDepth\t", chain ? "depth_pyramid_fragment.slang\tfsReduceLevel\t" : "depth_pyramid_build.slang\tcsFromLevel\t",
                              "ambient_occlusion.slang\tfsHorizon\t", "ambient_occlusion.slang\tfsSpatialH\t", "ambient_occlusion.slang\tfsSpatialV\t", "ambient_occlusion.slang\tfsTemporal\t", "ambient_occlusion.slang\tfsUpsample\t"}) {
        if (text.find(entry) == std::string::npos) std::printf("    not asked: %s\n", entry);
        JAGE_CHECK(text.find(entry) != std::string::npos);
    }
    // the horizon pass reads the pyramid, so every request of it is in the device's form
    std::size_t horizon = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line(text.data() + at, end - at);
        at = end + 1;
        if (line.find("ambient_occlusion.slang\tfsHorizon\t") == std::string_view::npos) continue;
        ++horizon;
        JAGE_CHECK((line.find("JAGE_PYRAMID_TEXTURE=1") != std::string_view::npos) == chain);
    }
    JAGE_CHECK(horizon > 0);
    // and never the other form's: a pack for this device holds no entry it cannot run
    for (const char* entry : {chain ? "depth_pyramid_build.slang\t" : "depth_pyramid_fragment.slang\t"}) JAGE_CHECK(text.find(entry) == std::string::npos);
}

JAGE_TEST(aogpu, zero_intensity_and_the_form_off_pay_nothing_and_still_frames_follow_the_form) {
    Jobs jobs;
    rn::AmbientOcclusionSettings none;
    none.intensity = 0;
    AoHarness h(rn::AoSceneKind::Contact, none);
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    const std::vector<float> zero = h.render(0, true);
    JAGE_CHECK(h.renderer->stats().ambient_occlusion == rn::AmbientOcclusionForm::Off);
    h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    const std::vector<float> off = h.render(0, true);
    JAGE_CHECK(!zero.empty() && zero == off && h.renderer->still_frames() == 1);
    h.feature->settings().intensity = 1;
    h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    (void)h.render(9, false);
    JAGE_CHECK(h.renderer->still_frames() == 32);
    h.camera().orthographic = true;
    (void)h.render(9, false);
    JAGE_CHECK(h.renderer->still_frames() == 1);
}

JAGE_TEST(aogpu, a_target_camera_and_a_second_screen_camera_leave_the_frame_cameras_history_alone) {
    Jobs jobs;
    AoHarness plain(rn::AoSceneKind::Contact, {});
    if (!jage::test::require_graphics_device(plain.dev, "ambient occlusion")) return;
    AoHarness busy(rn::AoSceneKind::Contact, {});
    JAGE_CHECK(plain.ok && busy.ok);
    const std::uint64_t texture = busy.renderer->create_render_texture("ao/minimap", 64, 48);
    JAGE_CHECK(texture != 0);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity minimap = busy.world.create(types), side = busy.world.create(types);
    *busy.world.get<jage::scene::Transform>(minimap) = *busy.world.get<jage::scene::Transform>(busy.scene.camera);
    *busy.world.get<jage::scene::Transform>(side) = *busy.world.get<jage::scene::Transform>(busy.scene.camera);
    busy.world.get<rn::Camera>(minimap)->target_texture.id = texture;
    busy.world.get<rn::Camera>(side)->priority = -1;
    const std::vector<float> a = plain.render(9, false, 32), b = busy.render(9, false, 32);
    std::printf("    largest difference %.6f, history used %d\n", max_difference(a, b), busy.feature->history_used() ? 1 : 0);
    JAGE_CHECK(busy.feature->history_used() && max_difference(a, b) < 1e-3);
}

JAGE_TEST(aogpu, a_far_plane_beyond_half_float_range_gives_the_same_occlusion) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    AoHarness near_far(rn::AoSceneKind::Contact, ao), far_far(rn::AoSceneKind::Contact, ao);
    if (!jage::test::require_graphics_device(near_far.dev, "ambient occlusion")) return;
    JAGE_CHECK(near_far.ok && far_far.ok);
    far_far.camera().far_plane = 100000;
    const std::vector<float> a = near_far.render(9, false), b = far_far.render(9, false);
    double worst = 0;
    std::size_t sky = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) {
        if (a[i] != a[i + 1] || a[i + 1] != a[i + 2]) { ++sky; continue; }
        worst = std::max(worst, std::fabs(static_cast<double>(a[i] - b[i])));
    }
    std::printf("    largest difference %.5f over the ground, %zu sky pixels\n", worst, sky);
    JAGE_CHECK(worst < 0.02);
}

JAGE_TEST(aogpu, the_pyramid_is_read_at_a_large_radius_without_halos_and_with_the_reference) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.radius = 1.5f;
    for (const rn::AoSceneKind kind : {rn::AoSceneKind::Contact, rn::AoSceneKind::Corner}) {
        AoHarness h(kind, ao, 768, 432);
        if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
        JAGE_CHECK(h.ok);
        rn::AoMeasure m;
        std::vector<float> buffer;
        JAGE_CHECK(rn::measure_ao_scene(*h.renderer, h.world, h.scene, *h.feature, h.settings, 24, 4, 0, m, buffer, h.error));
        std::printf("    %s at 768x432, radius 1.5: where occluded %.4f (none %.4f) over %zu, halo %.4f against %.4f\n", std::string(rn::ao_scene_kind_name(kind)).c_str(), m.mae_occluded, m.mae_occluded_without,
                    m.occluded, m.halo, m.halo_reference);
        JAGE_CHECK(m.occluded > 100 && m.mae_occluded < 0.5 * m.mae_occluded_without);
        if (kind == rn::AoSceneKind::Contact) JAGE_CHECK(m.halo_pixels > 30 && m.halo - m.halo_reference < 0.03);
    }
}

// Indirect diffuse alone (no sun, no reflections) under two ambients: without a bent normal the occlusion scales both alike.
double bent_normal_effect(rn::ShEvaluation evaluation) {
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    AoHarness h(rn::AoSceneKind::Contact, ao, 384, 216);
    if (!h.ok) return -1;
    h.settings.sh_evaluation = evaluation;
    h.sun_off();
    rn::Environment& env = h.environment();
    env.ambient_mode = rn::AmbientMode::Trilight;
    env.reflection_intensity = 0;
    env.ambient_equator_color = {0, 0, 0, 1};
    auto lit = [&](float sky, float ground, rn::AmbientOcclusionForm form) {
        env.ambient_sky_color = {sky, sky, sky, 1};
        env.ambient_ground_color = {ground, ground, ground, 1};
        h.settings.ambient_occlusion = form;
        return h.render(0, false);
    };
    const std::vector<float> sky_on = lit(1, 0, rn::AmbientOcclusionForm::Full), ground_on = lit(0, 1, rn::AmbientOcclusionForm::Full);
    const std::vector<float> sky_off = lit(1, 0, rn::AmbientOcclusionForm::Off), ground_off = lit(0, 1, rn::AmbientOcclusionForm::Off);
    h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    const std::vector<float> vis = h.render(9, false);
    float sky_max = 0, ground_max = 0;
    for (std::size_t i = 1; i < sky_off.size(); i += 4) { sky_max = std::max(sky_max, sky_off[i]); ground_max = std::max(ground_max, ground_off[i]); }
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t i = 1; i < sky_off.size(); i += 4) {
        if (vis[i] > 0.9f || sky_off[i] < 0.2f * sky_max || ground_off[i] < 0.2f * ground_max) continue;
        sum += std::fabs(static_cast<double>(sky_on[i] / sky_off[i] - ground_on[i] / ground_off[i]));
        ++n;
    }
    std::printf("    sh evaluation %d: the two ambients' occlusion factors differ by %.4f on average over %zu occluded pixels\n", static_cast<int>(evaluation), n > 0 ? sum / static_cast<double>(n) : 0.0, n);
    return n > 20 ? sum / static_cast<double>(n) : 0.0;
}

JAGE_TEST(aogpu, the_ambient_light_follows_the_bent_normal_in_the_full_and_the_reduced_lit_paths) {
    Jobs jobs;
    if (!jage::test::require_native_backend("ambient occlusion")) return;
    JAGE_CHECK(bent_normal_effect(rn::ShEvaluation::PerPixel) > 0.02);
    JAGE_CHECK(bent_normal_effect(rn::ShEvaluation::Mixed) > 0.02);
}

JAGE_TEST(aogpu, specular_occlusion_darkens_reflections_and_the_diffuse_takes_the_multi_bounce) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    AoHarness h(rn::AoSceneKind::Contact, ao);
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    const std::vector<float> vis = h.render(9, false);
    auto pair = [&](std::vector<float>& on, std::vector<float>& off) {
        h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        on = h.render(0, false);
        h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
        off = h.render(0, false);
        h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    };
    // every surface metal: no diffuse, the sun's direct light alike in both, so what differs is the occluded reflection
    rn::MaterialStore& store = h.renderer->materials();
    std::vector<std::pair<std::string, rn::GpuMaterial>> kept;
    for (const char* key : {"ao/stone", "ao/plaster", "ao/wood", "ao/dark-wood"}) {
        const std::uint32_t at = store.find(key);
        JAGE_CHECK(store.record(at) != nullptr);
        rn::GpuMaterial metal = *store.record(at);
        kept.emplace_back(key, metal);
        metal.metallic = 1; metal.smoothness = 0.6f;
        metal.base_color[0] = metal.base_color[1] = metal.base_color[2] = 0.9f;
        (void)store.add(key, metal, "Lit", false, false);
    }
    rn::Environment& env = h.environment();
    env.reflection_intensity = 1;
    std::vector<float> on, off;
    pair(on, off);
    for (const auto& [key, record] : kept) (void)store.add(key, record, "Lit", false, false);
    double lost = 0, had = 0;
    std::size_t n = 0;
    for (std::size_t i = 1; i < on.size(); i += 4) if (vis[i] < 0.7f) { lost += static_cast<double>(off[i] - on[i]); had += static_cast<double>(off[i]); ++n; }
    std::printf("    reflections at %zu occluded pixels: %.4f of their light lost\n", n, had > 0 ? lost / had : 0.0);
    JAGE_CHECK(n > 20 && lost > 0.005 * had);
    // the ambient alone: the factor is the multi-bounce fit of the visibility, never the visibility itself
    h.sun_off();
    env.ambient_mode = rn::AmbientMode::Flat;
    env.ambient_sky_color = {1, 1, 1, 1};
    env.reflection_intensity = 0;
    pair(on, off);
    double lift = 0, worst = 0;
    n = 0;
    for (std::size_t i = 0; i < on.size(); i += 4) {
        const float v = vis[i];
        if (v > 0.85f || v < 0.2f || off[i] < 1e-5f) continue;
        const double factor = static_cast<double>(on[i] / off[i]);
        lift += factor - static_cast<double>(v);
        worst = std::max(worst, factor - 1.0);
        ++n;
    }
    lift = n > 0 ? lift / static_cast<double>(n) : 0.0;
    std::printf("    diffuse at %zu occluded pixels: the factor exceeds the visibility by %.4f on average\n", n, lift);
    JAGE_CHECK(n > 20 && lift > 0.01 && worst < 1e-4);
}

namespace {
// A metal ball of 1 m in the air or on the ground beside a wall, the empty corner of the ground and two walls, or flat ground seen 35 degrees down
enum class MetalPlace { Air, Wall, Corner, Ground };
constexpr int kMetalWidth = 480, kMetalHeight = 360;
constexpr float kMetalFov = 40, kMetalRadius = 0.5f;
constexpr jage::schema::Vec3 kMetalEye{0, 0.2f, 3.5f};
std::size_t metal_pixel(int x, int y) { return static_cast<std::size_t>(y) * kMetalWidth + static_cast<std::size_t>(x); }

// `share`: what the occlusion leaves of each pixel's reflection (debug view 14), `seen`: its visibility (9); `lean`: the sine by which a normal map leans the ground's normal towards the camera
bool draw_metal(jage::rhi::Device& dev, MetalPlace where, float roughness, rn::AmbientOcclusionForm form, std::vector<float>& share, std::vector<float>& seen, std::string& error, std::optional<float> lean = {}) {
    rn::Renderer renderer(dev);
    if (!renderer.init(error)) return false;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const auto place = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, jage::ecs::TypeId with) {
        const jage::ecs::Entity e = world.create(std::vector<jage::ecs::TypeId>{jage::ecs::type_id<jage::scene::Transform>(), with});
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = pos; t->scale = scale;
        return e;
    };
    rn::GpuMaterial metal;
    metal.sampler = renderer.textures().sampler();
    metal.metallic = 1; metal.smoothness = 1 - roughness;
    if (lean) {
        std::vector<std::uint8_t> map;
        for (int k = 0; k < 16; ++k) for (const float c : {*lean, 0.0f, std::sqrt(1 - *lean * *lean), 1.0f}) map.push_back(static_cast<std::uint8_t>(std::lround((c * 0.5f + 0.5f) * 255)));
        metal.bump_map = renderer.textures().add_rgba8("occluded/lean", 4, 4, map, false);
    }
    const std::uint32_t material = renderer.materials().add("occluded/metal", metal, "Lit", false, false);
    const std::uint32_t ball = renderer.meshes().add_primitive("occluded/ball", rn::make_sphere(kMetalRadius, 96, 48)), cube = renderer.meshes().add_primitive("occluded/cube", rn::make_cube(1));
    std::uint64_t id = 740200;
    const auto shape = [&](std::uint32_t mesh, const jage::schema::Vec3& pos, const jage::schema::Vec3& scale) {
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(place(pos, scale, jage::ecs::type_id<rn::MeshRenderer>()));
        mr->mesh.id = id++; mr->material.id = id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
    };
    const bool ground = where == MetalPlace::Ground;
    if (ground) shape(renderer.meshes().add_primitive("occluded/ground", rn::make_plane(20, 1)), {}, {1, 1, 1});  // its tangent is +z, where the camera stands
    if (where == MetalPlace::Air || where == MetalPlace::Wall) shape(ball, {}, {1, 1, 1});
    if (where == MetalPlace::Wall || where == MetalPlace::Corner) { shape(cube, {0, -0.6f, 0}, {8, 0.2f, 8}); shape(cube, {0.62f, 0.5f, 0}, {0.2f, 2, 4}); }
    if (where == MetalPlace::Corner) shape(cube, {0, 0.5f, -0.6f}, {8, 2, 0.2f});
    world.get<rn::Environment>(place({}, {1, 1, 1}, jage::ecs::type_id<rn::Environment>()))->ambient_mode = rn::AmbientMode::Flat;
    const jage::ecs::Entity eye = place(ground ? jage::schema::Vec3{0, 1.2f, 1.714f} : kMetalEye, {1, 1, 1}, jage::ecs::type_id<rn::Camera>());
    if (ground) world.get<jage::scene::Transform>(eye)->rotation = {-0.30070580f, 0, 0, 0.95371695f};
    rn::Camera* cam = world.get<rn::Camera>(eye);
    cam->fov = kMetalFov; cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = 1; cam->main = true;
    cam->post_processing = false; cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 5;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = kMetalWidth; s.height = kMetalHeight; s.msaa = 1; s.ambient_occlusion = form;
    for (int k = 0; k < 18; ++k) {
        s.debug_view = k < 17 ? 9 : 14;
        world.advance_tick();
        if (!renderer.render_to_float(world, s, k < 17 ? seen : share, error)) return false;
    }
    return share.size() == seen.size() && share.size() == static_cast<std::size_t>(kMetalWidth) * kMetalHeight * 4;
}

struct MetalBall { double step = 0, least = 1, touching = 0; std::size_t pixels = 0, black = 0, at_ground = 0; };
MetalBall measure_metal_ball(const std::vector<float>& share, const std::vector<float>& seen) {
    // the ball's pixels that turn at least 15 degrees towards the camera; 2 where it stands on the ground
    std::vector<std::uint8_t> on(static_cast<std::size_t>(kMetalWidth) * kMetalHeight);
    const float across = std::tan(kMetalFov * 3.14159265f / 360.0f);
    for (int y = 0; y < kMetalHeight; ++y) for (int x = 0; x < kMetalWidth; ++x) {
        const float dx = (2 * (static_cast<float>(x) + 0.5f) / kMetalWidth - 1) * across * kMetalWidth / kMetalHeight, dy = (1 - 2 * (static_cast<float>(y) + 0.5f) / kMetalHeight) * across;
        const float len = std::sqrt(dx * dx + dy * dy + 1), b = (kMetalEye.y * dy - kMetalEye.z) / len;
        const float disc = b * b - (kMetalEye.y * kMetalEye.y + kMetalEye.z * kMetalEye.z - kMetalRadius * kMetalRadius);
        if (disc <= 0 || std::sqrt(disc) < 0.26f * kMetalRadius) continue;
        on[metal_pixel(x, y)] = kMetalEye.y + dy / len * (-b - std::sqrt(disc)) < -0.85f * kMetalRadius ? std::uint8_t{2} : std::uint8_t{1};
    }
    MetalBall out;
    for (int y = 0; y + 1 < kMetalHeight; ++y) for (int x = 0; x + 1 < kMetalWidth; ++x) {
        const std::size_t at = metal_pixel(x, y);
        if (on[at] == 0) continue;
        const double here = static_cast<double>(share[at * 4]);
        ++out.pixels; out.least = std::min(out.least, here);
        if (!(here >= 0.1) && !(seen[at * 4] <= 0.55f)) ++out.black;
        if (on[at] == 2) { ++out.at_ground; out.touching += here; }
        for (const std::size_t beside : {metal_pixel(x + 1, y), metal_pixel(x, y + 1)}) if (on[beside] != 0) out.step = std::max(out.step, std::fabs(here - static_cast<double>(share[beside * 4])));
    }
    out.touching /= static_cast<double>(std::max<std::size_t>(out.at_ground, 1));
    return out;
}
}  // namespace

JAGE_TEST(aogpu, smooth_metal_beside_a_wall_shows_no_hard_edge_and_stays_dark_in_a_corner) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    for (const rn::AmbientOcclusionForm form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) for (const float roughness : {0.05f, 0.3f}) {
        std::string error;
        std::vector<float> share, seen;
        const auto drawn = [&](MetalPlace where) {
            const bool ok = draw_metal(*dev, where, roughness, form, share, seen, error);
            if (!ok) std::printf("    %s\n", error.c_str());
            JAGE_CHECK(ok);
            return ok;
        };
        if (!drawn(MetalPlace::Air)) return;
        const MetalBall air = measure_metal_ball(share, seen);
        if (!drawn(MetalPlace::Wall)) return;
        const MetalBall wall = measure_metal_ball(share, seen);
        if (!drawn(MetalPlace::Corner)) return;
        // the corner of the three faces is drawn at 304, 267; the ground at 57, 308 lies more than a metre from both walls
        double corner = 0, corner_seen = 0, open = 0;
        for (int y = -10; y <= 10; ++y) for (int x = -10; x <= 10; ++x) {
            corner += static_cast<double>(share[metal_pixel(304 + x, 267 + y) * 4]) / 441;
            corner_seen += static_cast<double>(seen[metal_pixel(304 + x, 267 + y) * 4]) / 441;
            open += static_cast<double>(share[metal_pixel(57 + x, 308 + y) * 4]) / 441;
        }
        std::printf("    form %s, roughness %.2f: beside the wall the largest step is %.4f and %zu of %zu pixels are black that see over half the sky, %.4f stay where the ball stands (%zu pixels); "
                    "least in the air %.4f; in the corner stay %.4f (visibility %.4f), on open ground %.4f\n", std::string(rn::ambient_occlusion_form_name(form)).c_str(), static_cast<double>(roughness), wall.step,
                    wall.black, wall.pixels, wall.touching, wall.at_ground, air.least, corner, corner_seen, open);
        JAGE_CHECK(wall.pixels > 10000 && wall.at_ground > 40 && air.pixels == wall.pixels);
        JAGE_CHECK(wall.step < 0.2 && wall.black == 0);
        JAGE_CHECK(air.least > 0.999 && air.black == 0 && open > 0.999);
        JAGE_CHECK(corner < 0.5 && wall.touching < 0.2);
    }
}

// A map that leans the normal 30 degrees away from the camera mirrors a ray 25 degrees under the ground
JAGE_TEST(aogpu, a_smooth_ground_does_not_shine_where_its_normal_map_mirrors_from_under_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("ao-tests", true);
    if (!jage::test::require_graphics_device(dev, "ambient occlusion")) return;
    Jobs jobs;
    for (const float roughness : {0.05f, 0.35f}) {
        const auto middle = [&](std::optional<float> lean, double& seen_there) {
            std::string error;
            std::vector<float> share, seen;
            const bool ok = draw_metal(*dev, MetalPlace::Ground, roughness, rn::AmbientOcclusionForm::Full, share, seen, error, lean);
            if (!ok) std::printf("    %s\n", error.c_str());
            JAGE_CHECK(ok);
            double sum = 0;
            seen_there = 0;
            if (ok) for (int y = -10; y <= 10; ++y) for (int x = -10; x <= 10; ++x) {
                const std::size_t at = metal_pixel(kMetalWidth / 2 + x, kMetalHeight / 2 + y) * 4;
                sum += static_cast<double>(share[at]) / 441; seen_there += static_cast<double>(seen[at]) / 441;
            }
            return sum;
        };
        double seen_bare = 0, seen_flat = 0, seen_away = 0, seen_towards = 0;
        const double bare = middle({}, seen_bare), flat = middle(0.0f, seen_flat), away = middle(-0.5f, seen_away), towards = middle(0.5f, seen_towards);
        std::printf("    roughness %.2f: of the reflection stay %.4f without a map, %.4f with a flat one, %.4f leaning away from the camera, %.4f towards it (visibility %.3f, %.3f, %.3f, %.3f)\n",
                    static_cast<double>(roughness), bare, flat, away, towards, seen_bare, seen_flat, seen_away, seen_towards);
        JAGE_CHECK(bare > 0.999 && flat > 0.999);
        JAGE_CHECK(towards > 0.99);
        JAGE_CHECK(away < 0.35);
    }
}

namespace {
// Draw the search decision over the real prepass, before the filters can mix pixels.
struct AoWork final : rn::RendererFeature {
    std::string_view name() const noexcept override { return "AO work"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRendering; }
    bool requires_depth_normals() const noexcept override { return true; }
    bool requires_motion_depth() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        auto& renderer = frame.renderer;
        std::string error;
        auto* program = renderer.fullscreen_program_defined("ambient_occlusion.slang", "fsHorizon", {"JAGE_AO_WORK=1", "JAGE_PYRAMID_TEXTURE=1"},
                                                            jage::rhi::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
        JAGE_CHECK(program != nullptr);
        if (!program) { std::printf("    %s\n", error.c_str()); return; }
        rn::AmbientOcclusionSettings ao;
        ao.max_distance = 6.0f;
        const auto block = rn::ambient_occlusion_parameters(ao, frame.settings.ambient_occlusion, frame, {}, false, 0);
        const auto params = renderer.frame_constants(frame.graph, {reinterpret_cast<const std::uint8_t*>(&block), sizeof block}, "ao-count");
        renderer.add_fullscreen_pass(frame.graph, "ao-count", program, {frame.prepass_depth, frame.normals}, frame.color,
            static_cast<std::uint32_t>(block.target[0]), static_cast<std::uint32_t>(block.target[1]),
            [](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
                const std::uint32_t push[8] = {idx[0], idx[1]};
                std::memcpy(out, push, sizeof push);
                return sizeof push;
            }, params);
    }
};
}  // namespace

JAGE_TEST(aogpu, empty_and_mixed_tiles_search_only_in_range) {
    Jobs jobs;
    constexpr std::uint32_t w = 161, h = 97;
    AoHarness view(rn::AoSceneKind::Contact, {}, w, h);
    if (!jage::test::require_graphics_device(view.dev, "ambient occlusion")) return;
    JAGE_CHECK(view.ok);
    if (!view.ok) return;
    view.renderer->add_feature(std::make_unique<AoWork>());
    for (const auto form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        view.settings.ambient_occlusion = form;
        const auto work = view.render(0, false);
        JAGE_CHECK(work.size() == w * h * 4);
        if (work.size() != w * h * 4) return;
        const unsigned step = rn::ambient_occlusion_budget(form).divider;
        const unsigned aw = (w + step - 1) / step, ah = (h + step - 1) / step;
        unsigned empty = 0, mixed = 0, near_searches = 0, far_searches = 0, far_pixels = 0, wrong = 0;
        for (unsigned ty = 0; ty < ah; ty += 8) for (unsigned tx = 0; tx < aw; tx += 8) {
            unsigned sky = 0, surface = 0;
            for (unsigned y = ty; y < std::min(ah, ty + 8); ++y) for (unsigned x = tx; x < std::min(aw, tx + 8); ++x) {
                const float* pixel = &work[(y * w + x) * 4];
                if (pixel[0] == 1) {
                    ++sky;
                    if (pixel[2] != 1) ++wrong;
                } else {
                    ++surface;
                    if (pixel[1] >= 0) {
                        ++far_pixels;
                        if (pixel[2] != 1) ++far_searches;
                    } else if (pixel[2] == 0) ++near_searches;
                    else ++wrong;
                }
            }
            if (surface == 0) ++empty;
            else if (sky != 0) ++mixed;
        }
        std::printf("    AO work %s empty %u mixed %u near searches %u far %u/%u wrong %u\n",
                    rn::ambient_occlusion_form_name(form).data(), empty, mixed, near_searches, far_searches, far_pixels, wrong);
        JAGE_CHECK(empty > 0 && mixed > 0 && near_searches > 0 && far_pixels > 0);
        JAGE_CHECK(far_searches == 0);
        JAGE_CHECK(wrong == 0);
    }
}

JAGE_TEST(aogpu, beyond_max_distance_the_image_is_the_one_without_occlusion) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    ao.max_distance = 0.5f;
    AoHarness h(rn::AoSceneKind::Contact, ao);
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    h.settings.sun_visibility = false;
    const std::vector<float> searched = h.render(0, false);
    JAGE_CHECK(!h.renderer->stats().sun_visibility);
    h.settings.sun_visibility = true;
    const std::vector<float> on = h.render(0, false);
    const bool resolved = h.renderer->stats().sun_visibility;
    JAGE_CHECK(resolved == expects_sun_visibility(*h.renderer));
    const double search_error = rn::fill_test::shadow_difference("far search / pass", h.settings.width, searched, on);
    JAGE_CHECK(h.renderer->stats().ambient_occlusion == rn::AmbientOcclusionForm::Full);
    h.settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    const std::vector<float> off = h.render(0, false);
    double brightest = 0;
    for (const float x : off) brightest = std::max(brightest, static_cast<double>(x));
    JAGE_CHECK(h.renderer->stats().sun_visibility == resolved);
    const ShadowStrays strays = shadow_strays("far search / pass", h.settings.width, searched, on, brightest * 2e-3, brightest * 2e-2);
    JAGE_CHECK(std::isfinite(search_error) && strays.outside == 0 && strays.apart * 100 <= searched.size() / 4);
    JAGE_CHECK(rn::fill_test::shadow_difference("far AO / no AO", h.settings.width, on, off) <= brightest * 2e-3);  // the bent normal's octahedral half floats
}

JAGE_TEST(aogpu, an_orthographic_view_occludes_alike_at_any_distance_and_volumes_scale_the_radius) {
    Jobs jobs;
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    ao.max_distance = 10000;  // the far camera stands 400 m back
    AoHarness near_cam(rn::AoSceneKind::Contact, ao), far_cam(rn::AoSceneKind::Contact, ao);
    if (!jage::test::require_graphics_device(near_cam.dev, "ambient occlusion")) return;
    JAGE_CHECK(near_cam.ok && far_cam.ok);
    auto ortho = [](AoHarness& h, float back) {
        rn::Camera& c = h.camera();
        c.orthographic = true; c.ortho_size = 3; c.far_plane = back + 50;
        jage::scene::Transform* t = h.world.get<jage::scene::Transform>(h.scene.camera);
        const rn::Mat4 m = rn::Mat4::trs(t->position, t->rotation, {1, 1, 1});
        t->position = {t->position.x + m.at(0, 2) * back, t->position.y + m.at(1, 2) * back, t->position.z + m.at(2, 2) * back};  // the view looks along -z
    };
    ortho(near_cam, 30);  // both behind the scene: the near plane cuts nothing
    ortho(far_cam, 400);
    const std::vector<float> a = near_cam.render(9, false), b = far_cam.render(9, false);
    float darkest = 1;
    for (std::size_t i = 0; i < a.size(); i += 4) if (a[i] == a[i + 1] && a[i + 1] == a[i + 2]) darkest = std::min(darkest, a[i]);  // the sky is not grey in view 9
    double mean_a = 0, mean_b = 0;
    std::size_t at_diff = 0;
    double most = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); i += 4) { const double x = static_cast<double>(a[i]), y = static_cast<double>(b[i]); mean_a += x; mean_b += y; if (std::fabs(x - y) > most) { most = std::fabs(x - y); at_diff = i / 4; } }
    std::printf("    darkest %.3f, largest difference %.5f at pixel %zu, means %.4f and %.4f\n", static_cast<double>(darkest), max_difference(a, b), at_diff, mean_a * 4 / static_cast<double>(a.size()), mean_b * 4 / static_cast<double>(b.size()));
    JAGE_CHECK(darkest < 0.7f && max_difference(a, b) < 0.02);
    // a volume's radius factor 2 draws as the feature's radius doubled
    AoHarness volume(rn::AoSceneKind::Contact, ao), doubled(rn::AoSceneKind::Contact, [&] { rn::AmbientOcclusionSettings d = ao; d.radius *= 2; return d; }());
    JAGE_CHECK(volume.ok && doubled.ok);
    rn::VolumeProfile prof;
    prof.settings.ambient_occlusion.radius = {2, true};
    volume.renderer->volumes().bind_profile(583, prof);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    volume.world.get<rn::Volume>(volume.world.create(types))->profile.id = 583;
    const std::vector<float> v = volume.render(0, true), d = doubled.render(0, true);
    std::printf("    volume against doubled radius %.6f\n", max_difference(v, d));
    JAGE_CHECK(max_difference(v, d) < 1e-6);
}

JAGE_TEST(aogpu, a_converged_still_repeats_bit_for_bit_after_a_history_reset) {
    Jobs jobs;
    AoHarness h(rn::AoSceneKind::Contact, {});
    if (!jage::test::require_graphics_device(h.dev, "ambient occlusion")) return;
    JAGE_CHECK(h.ok);
    const std::vector<float> first = h.render(9, false, 32);
    h.feature->reset_history();
    const std::vector<float> second = h.render(9, false, 32);
    JAGE_CHECK(!first.empty() && first == second);
}

namespace {
// eight boxes in the shape of a person over a floor, on one skin or as eight objects, seen from behind by a camera of its own
enum class Move { Stand, Drift, Run, Turn, Pan, Leave, Approach };
struct MovingFigure {
    static constexpr std::uint32_t kWidth = 320, kHeight = 360, kHeld = 32;
    static constexpr std::uint64_t kSkinned = 0x7A0A0001, kBox = 0x7A0A0002, kFloor = 0x7A0A0003, kGrey = 0x7A0A0011;
    static constexpr jage::schema::Vec3 kSize[8] = {{0.40f, 0.60f, 0.24f}, {0.20f, 0.24f, 0.22f}, {0.11f, 0.62f, 0.12f}, {0.11f, 0.62f, 0.12f}, {0.17f, 0.44f, 0.18f}, {0.17f, 0.44f, 0.18f}, {0.12f, 0.46f, 0.14f}, {0.12f, 0.46f, 0.14f}};
    struct Part { jage::schema::Vec3 at; float pitch = 0; };
    struct Error { double body = 0, body_bad = 0, body_jump = 0, floor = 0, floor_bad = 0, rest = 0; std::size_t body_pixels = 0, floor_pixels = 0; };

    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::AmbientOcclusionFeature* feature = nullptr;
    rn::RenderSettings settings;
    std::vector<jage::ecs::Entity> figure;
    jage::ecs::Entity camera;
    Part parts[8];
    jage::schema::Vec3 root;
    float yaw = 0;
    bool skinned = true, ok = false;
    std::uint32_t grey = 0, red = 0;
    std::string error;

    explicit MovingFigure(bool on_skin, rn::AmbientOcclusionForm form = rn::AmbientOcclusionForm::Full) : skinned(on_skin) {
        dev = jage::test::try_create_native_device("ao-moving", true);
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error)) return;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        rn::GpuMaterial m;
        m.sampler = renderer->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        grey = renderer->materials().add("ao-moving/grey", m, "Lit", false, false);
        m.base_color[0] = 1; m.base_color[1] = m.base_color[2] = 0; m.flags = rn::kUnlit;
        red = renderer->materials().add("ao-moving/red", m, "Unlit", false, false);
        renderer->bind_material(kGrey, grey);
        renderer->bind_material(kGrey + 1, grey);
        renderer->bind_mesh(kFloor, renderer->meshes().add_primitive("ao-moving/floor", rn::make_plane(60, 1)));
        renderer->bind_mesh(kBox, renderer->meshes().add_primitive("ao-moving/box", rn::make_cube(1)));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        auto add = [&](std::uint64_t mesh, std::uint64_t material) {
            const jage::ecs::Entity e = world.create(types);
            world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
            world.get<rn::MeshRenderer>(e)->material.id = material;
            return e;
        };
        (void)add(kFloor, kGrey + 1);
        if (skinned) {
            jage::assets::MeshBlob blob;
            blob.lods.emplace_back().mesh = one_skin();
            renderer->bind_mesh(kSkinned, renderer->meshes().add_primitive("ao-moving/skin", blob.lods[0].mesh));
            const jage::assets::Mat4 inverse_bind[8] = {};
            if (!renderer->bind_skin(kSkinned, blob, inverse_bind)) { error = "bind_skin refused the figure"; return; }
            figure.push_back(add(kSkinned, kGrey));
            if (!world.add(figure[0], jage::ecs::type_id<rn::SkinnedMesh>())) { error = "no SkinnedMesh"; return; }
            world.get<rn::SkinnedMesh>(figure[0])->update_when_offscreen = true;
            renderer->set_pose_source([this](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) {
                for (std::size_t k = 0; k < bones.size() && k < 8; ++k) bones[k] = rn::Mat4::trs(parts[k].at, rn::quat_from_euler_degrees(parts[k].pitch, 0, 0), {1, 1, 1});
                return true;
            });
        } else for (std::size_t k = 0; k < 8; ++k) figure.push_back(add(kBox, kGrey));
        const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(camera_types);
        rn::Camera& c = *world.get<rn::Camera>(camera);
        c.fov = 40; c.near_plane = 0.1f; c.far_plane = 200; c.msaa = 1; c.main = true; c.post_processing = false;
        rn::AmbientOcclusionSettings ao;
        ao.radius = 1;
        ao.max_form = form;
        auto f = std::make_unique<rn::AmbientOcclusionFeature>(ao);
        feature = f.get();
        renderer->add_feature(std::move(f));
        settings = rn::test_scene_settings();
        settings.width = kWidth; settings.height = kHeight; settings.msaa = 1; settings.ambient_occlusion = form;
        ok = true;
    }
    ~MovingFigure() { if (renderer) renderer->set_pose_source({}); }

    static jage::assets::MeshPrimitive one_skin() {
        jage::assets::MeshPrimitive all;
        for (std::uint16_t k = 0; k < 8; ++k) {
            const jage::assets::MeshPrimitive box = rn::make_cube(1);
            const auto first = static_cast<std::uint32_t>(all.positions.size());
            for (std::size_t v = 0; v < box.positions.size(); ++v) {
                all.positions.push_back({box.positions[v].x * kSize[k].x, box.positions[v].y * kSize[k].y, box.positions[v].z * kSize[k].z});
                all.normals.push_back(box.normals[v]);
                if (v < box.tangents.size()) all.tangents.push_back(box.tangents[v]);
                if (v < box.uv0.size()) all.uv0.push_back(box.uv0[v]);
                for (int w = 0; w < 4; ++w) { all.joints.push_back(w == 0 ? k : std::uint16_t{0}); all.weights.push_back(w == 0 ? 1.0f : 0.0f); }
            }
            for (const std::uint32_t i : box.indices) all.indices.push_back(first + i);
        }
        return all;
    }

    void place(Move move, int step) {
        const bool runs = move == Move::Run || move == Move::Approach;
        const float t = static_cast<float>(step) / 60.0f, stride = runs ? std::sin(2.0f * 3.14159265f * 1.4f * t) : 0.0f, lift = runs ? std::cos(2.0f * 3.14159265f * 1.4f * t) : 0.0f;
        root = {move == Move::Leave ? 0.4f + 1.6f * t : 0.0f, 0, move == Move::Run ? 4.0f * t : move == Move::Approach ? 1.6f - 4.0f * t : 0.0f};
        yaw = move == Move::Turn ? 300.0f * t : move == Move::Approach ? 180.0f : 0.0f;
        parts[0] = {{0, 1.18f, 0}, 0};
        parts[1] = {{0, 1.62f, 0}, 0};
        for (int k = 0; k < 2; ++k) {
            const float side = k == 0 ? -1.0f : 1.0f, swing = side * stride, up = std::max(0.0f, side * lift);
            auto turned = [](jage::schema::Vec3 pivot, float pitch, float down) {
                const rn::Mat4 m = rn::Mat4::trs(pivot, rn::quat_from_euler_degrees(pitch, 0, 0), {1, 1, 1});
                return jage::schema::Vec3{m.at(0, 3) - m.at(0, 1) * down, m.at(1, 3) - m.at(1, 1) * down, m.at(2, 3) - m.at(2, 1) * down};
            };
            const jage::schema::Vec3 hip{side * 0.11f, 0.89f, 0}, shoulder{side * 0.27f, 1.44f, 0};
            const float thigh = -40.0f * swing, shin = thigh + 70.0f * up;
            parts[2 + k] = {turned(shoulder, 40.0f * swing, 0.31f), 40.0f * swing};
            parts[4 + k] = {turned(hip, thigh, 0.22f), thigh};
            parts[6 + k] = {turned(turned(hip, thigh, 0.43f), shin, 0.23f), shin};
        }
        const rn::Mat4 body = rn::Mat4::trs(root, rn::quat_from_euler_degrees(0, yaw, 0), {1, 1, 1});
        if (skinned) {
            jage::scene::Transform& at = *world.get<jage::scene::Transform>(figure[0]);
            at.position = root;
            at.rotation = rn::quat_from_euler_degrees(0, yaw, 0);
        } else for (std::size_t k = 0; k < 8; ++k) {
            jage::scene::Transform& at = *world.get<jage::scene::Transform>(figure[k]);
            at.position = body.transform_point(parts[k].at);
            at.rotation = rn::quat_from_euler_degrees(parts[k].pitch, yaw, 0);
            at.scale = kSize[k];
        }
        jage::scene::Transform& eye = *world.get<jage::scene::Transform>(camera);
        eye.position = {0.4f + (move == Move::Drift ? 0.02f * static_cast<float>(step) : 0.0f), 1.55f, (move == Move::Run ? root.z : 0.0f) - 3.6f};
        eye.rotation = rn::quat_from_euler_degrees(-9, 180.0f + (move == Move::Pan ? 12.0f * std::sin(2.0f * 3.14159265f * 1.35f * t) : 0.0f), 0);
    }
    bool draw(std::uint32_t view, std::vector<float>& out) {
        rn::RenderSettings s = settings;
        s.debug_view = view;
        world.advance_tick();
        return renderer->render_to_float(world, s, out, error);
    }
    // the last two of `step` steps of `move` against their poses held still: mean, share more than 0.08 apart, share whose error jumps by 8 of 255, change at rest
    Error against_held(Move move, int step) {
        std::vector<float> moving[2], held[2], before, mask;
        feature->reset_history();
        for (int k = 0; k <= step; ++k) { place(move, k); if (!draw(9, moving[k == step ? 1 : 0])) return {}; }
        for (int n = 0; n < 2; ++n) {
            place(move, step - 1 + n);
            feature->reset_history();
            for (std::uint32_t k = 0; k < kHeld; ++k) { before.swap(held[n]); if (!draw(9, held[n])) return {}; }
        }
        renderer->bind_material(kGrey, red);
        const bool masked = draw(0, mask);
        renderer->bind_material(kGrey, grey);
        Error e;
        if (!masked) return e;
        auto on_body = [&](std::size_t i) { return mask[i] > 4.0f * (mask[i + 1] + 0.01f); };
        std::uint32_t left = kWidth, right = 0, bottom = 0;
        for (std::size_t i = 0; i < mask.size(); i += 4) if (on_body(i)) {
            const auto x = static_cast<std::uint32_t>(i / 4 % kWidth), y = static_cast<std::uint32_t>(i / 4 / kWidth);
            left = std::min(left, x); right = std::max(right, x); bottom = std::max(bottom, y);
        }
        for (std::size_t i = 0; i < mask.size(); i += 4) {
            auto shown = [i](const std::vector<float>& v) { return v[i] == v[i + 1] && v[i] == v[i + 2]; };  // the sky is not grey
            if (!shown(moving[1]) || !shown(held[1])) continue;
            const double off = static_cast<double>(moving[1][i]) - static_cast<double>(held[1][i]), d = std::fabs(off);
            e.rest += std::fabs(static_cast<double>(held[1][i]) - static_cast<double>(before[i])) / static_cast<double>(kWidth * kHeight);
            const auto x = static_cast<std::uint32_t>(i / 4 % kWidth), y = static_cast<std::uint32_t>(i / 4 / kWidth);
            if (on_body(i)) {
                e.body += d; e.body_bad += d > 0.08 ? 1 : 0; ++e.body_pixels;
                if (shown(moving[0]) && shown(held[0]) && std::fabs(off - (static_cast<double>(moving[0][i]) - static_cast<double>(held[0][i]))) > 8.0 / 255.0) e.body_jump += 1;
            }
            else if (x + 50 > left && x < right + 50 && y + 50 > bottom && y < bottom + 50) { e.floor += d; e.floor_bad += d > 0.08 ? 1 : 0; ++e.floor_pixels; }
        }
        const double nb = static_cast<double>(std::max<std::size_t>(e.body_pixels, 1)), nf = static_cast<double>(std::max<std::size_t>(e.floor_pixels, 1));
        e.body /= nb; e.body_bad /= nb; e.body_jump /= nb; e.floor /= nf; e.floor_bad /= nf;
        return e;
    }
};

// The top is above the view and the bottom is on the floor.
jage::assets::MeshPrimitive post_sides() {
    jage::assets::MeshPrimitive m;
    m.bounds_min = {-0.5f, -0.5f, -0.5f};
    m.bounds_max = {0.5f, 0.5f, 0.5f};
    constexpr std::uint32_t count = 48;
    for (std::uint32_t i = 0; i < count; ++i) {
        const float angle = 6.28318531f * static_cast<float>(i) / static_cast<float>(count);
        const float x = std::cos(angle), z = std::sin(angle);
        for (const float y : {-0.5f, 0.5f}) {
            m.positions.push_back({x * 0.5f, y, z * 0.5f});
            m.normals.push_back({x, 0, z});
            m.tangents.push_back({-z, 0, x, 1});
        }
        const std::uint32_t a = i * 2, b = (i + 1) % count * 2;
        m.indices.insert(m.indices.end(), {a, a + 1, b, b, a + 1, b + 1});
    }
    return m;
}

// From the dark floor seen through the gap towards the camera, four pixels apart on either axis.
int gap_step(int end_y, const auto& level) {
    int step = 0;
    for (int y = -96; y < end_y; ++y) for (int x = -30; x < 30; ++x) {
        const int a = level(x, y);
        if (x + 4 < 30) step = std::max(step, std::abs(a - level(x + 4, y)));
        if (y + 4 < end_y) step = std::max(step, std::abs(a - level(x, y + 4)));
    }
    return step;
}
}  // namespace

JAGE_TEST(aogpu, shade_between_standing_feet_is_smooth_and_deepens_at_contact) {
    Jobs jobs;
    using Form = rn::AmbientOcclusionForm;
    constexpr int width = 448, height = 864;
    const auto pixel = [](int x, int y) {
        return static_cast<std::size_t>(((height / 2 + y) * width + width / 2 + x) * 4);
    };
    for (const std::string_view shape : {"boxes", "cylinders", "figure"}) {
        const bool cylinders = shape == "cylinders";
        MovingFigure f(shape == "figure");
        if (!jage::test::require_graphics_device(f.dev, "ambient occlusion")) return;
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        f.place(Move::Stand, 0);
        if (!f.skinned) {
            for (std::size_t k = 0; k < 6; ++k) f.world.destroy(f.figure[k]);
            if (cylinders) f.renderer->bind_mesh(MovingFigure::kBox, f.renderer->meshes().add_primitive("ao/post", post_sides()));
            const float offset = cylinders ? 0.11f : 0.10f;
            for (std::size_t k = 6; k < 8; ++k) {
                auto& t = *f.world.get<jage::scene::Transform>(f.figure[k]);
                t.position = {k == 6 ? -offset : offset, 0.5f, 0};
                t.scale = {0.12f, 1, cylinders ? 0.12f : 0.14f};
            }
        }
        rn::GpuMaterial matte;
        matte.sampler = f.renderer->textures().sampler();
        matte.base_color[0] = matte.base_color[1] = matte.base_color[2] = 0.18f;
        matte.smoothness = 0;
        f.renderer->bind_material(MovingFigure::kGrey + 1, f.renderer->materials().add("ao/floor", matte, "Lit", false, false));
        f.settings.width = width; f.settings.height = height;
        auto& eye = *f.world.get<jage::scene::Transform>(f.camera);
        eye.position = {0, 1.3f, -2.251666f};
        eye.rotation = rn::quat_from_euler_degrees(-30, 180, 0);
        auto& cam = *f.world.get<rn::Camera>(f.camera);
        cam.fov = 24; cam.exposure_mode = rn::ExposureMode::Fixed; cam.ev100 = 5;
        auto& env = *f.world.get<rn::Environment>(f.world.create<jage::scene::Transform, rn::Environment>());
        env.ambient_mode = rn::AmbientMode::Flat;
        env.ambient_sky_color = {0.0003f, 0.0003f, 0.0003f, 1};
        env.reflection_intensity = 0;
        const auto hold = [&](std::uint32_t view, std::vector<float>& values) {
            f.feature->reset_history();
            const bool off = f.settings.ambient_occlusion == Form::Off;
            for (std::uint32_t k = 0; k < (off ? 1u : MovingFigure::kHeld); ++k) {
                if (!f.draw(view, values)) { std::printf("    %s\n", f.error.c_str()); JAGE_CHECK(false); return false; }
            }
            JAGE_CHECK(f.feature->form() == f.settings.ambient_occlusion);
            if (!off) JAGE_CHECK(f.feature->history_used());
            JAGE_CHECK(values.size() == width * height * 4);
            return values.size() == width * height * 4;
        };
        std::vector<float> lit;
        float exposure = 0;
        for (const Form form : {Form::Off, Form::Full, Form::Half}) {
            f.settings.ambient_occlusion = form;
            if (!hold(0, lit)) return;
            // Expose the open floor once at 63 of 255 and keep that exposure for both forms.
            if (form == Form::Off) {
                const float open = lit[pixel(0, 0)];
                JAGE_CHECK(open > 0);
                if (!(open > 0)) return;
                exposure = jage::assets::srgb_to_linear(63.0f / 255.0f) / open;
            }
            const auto level = [&](int x, int y) {
                const float c = jage::assets::linear_to_srgb(lit[pixel(x, y)] * exposure);
                return static_cast<int>(255 * c + 0.5f);
            };
            const int step = gap_step(15, level);
            const auto strip = [&](int at) {
                int sum = 0;
                for (int y = -8; y < 8; ++y) for (int x = at - 2; x < at + 2; ++x) sum += level(x, y);
                return static_cast<double>(sum) / 64;
            };
            const int side = shape == "boxes" ? 25 : 33;
            const double left = strip(-side), middle = strip(0), right = strip(side);
            std::printf("    gap %s %s: step4 %d/255, left %.2f middle %.2f right %.2f\n",
                        shape.data(), std::string(rn::ambient_occlusion_form_name(form)).c_str(), step, left, middle, right);
            JAGE_CHECK(step <= 3);
            if (form == Form::Off) JAGE_CHECK(step == 0 && left == middle && middle == right);
            else JAGE_CHECK(middle < 63 && middle > left && middle > right);
            if (cylinders && form != Form::Off) {
                // Check the 60 by 60 patch behind the posts before the floor material attenuates the noise.
                std::vector<float> visibility;
                if (!hold(9, visibility)) return;
                const int jump = gap_step(-36, [&](int x, int y) {
                    return static_cast<int>(255 * visibility[pixel(x, y)] + 0.5f);
                });
                std::printf("    cylinder visibility step4 %d/255\n", jump);
                JAGE_CHECK(jump <= 8);
            }
        }
    }
}

// no patch and no flicker on a moving body, no trail on the floor, and no more noise at rest than the limits say
JAGE_TEST(aogpu, a_moving_figures_occlusion_is_that_of_its_pose_held_still) {
    Jobs jobs;
    struct Case { bool skinned; rn::AmbientOcclusionForm form; const char* name; Move move; double body, body_bad, body_jump, floor, floor_bad, rest; };
    constexpr auto kFull = rn::AmbientOcclusionForm::Full, kHalf = rn::AmbientOcclusionForm::Half;
    constexpr Case kCases[] = {
        {true, kFull, "run", Move::Run, 0.024, 0.053, 0.083, 0.018, 0.025, 0.00014},  // before: .0374 .0682 .1138 .0286 .0462
        {true, kFull, "turn", Move::Turn, 0.022, 0.058, 0.132, 0.0095, 0.0065, 0.00014},  // before: .0331 .0849 .1699 .0136 .0131
        {true, kFull, "leave", Move::Leave, 0.020, 0.027, 0.115, 0.015, 0.010, 0.00014},  // before: .0332 .0497 .1657 .0246 .0238
        {true, kFull, "pan", Move::Pan, 0.0145, 0.026, 0.175, 0.0065, 0.004, 0.00014},  // before: .0243 .0446 .3121 .0147 .0268
        {true, kFull, "drift", Move::Drift, 0.0235, 0.059, 0.162, 0.0065, 0.002, 0.00014},  // before: .0388 .0810 .2086 .0157 .0093
        {true, kFull, "approach", Move::Approach, 0.025, 0.042, 0.083, 0.016, 0.020, 0.00014},  // before: .0445 .0707 .1398 .0241 .0349
        {true, kFull, "stand", Move::Stand, 0.0008, 0.001, 0.001, 0.0012, 0.001, 0.00014},  // before: .0004 .0000 .0003 .0007 .0000
        {true, kHalf, "run", Move::Run, 0.025, 0.062, 0.110, 0.0195, 0.025, 0.00026},  // before: .0377 .0808 .1446 .0287 .0430
        {true, kHalf, "turn", Move::Turn, 0.024, 0.059, 0.141, 0.0107, 0.0083, 0.00026},  // before: .0334 .0855 .1775 .0138 .0156
        {true, kHalf, "leave", Move::Leave, 0.022, 0.039, 0.137, 0.0143, 0.0155, 0.00026},  // before: .0328 .0580 .1698 .0224 .0328
        {true, kHalf, "pan", Move::Pan, 0.0155, 0.034, 0.200, 0.0076, 0.003, 0.00026},  // before: .0247 .0516 .3383 .0152 .0336
        {false, kFull, "run", Move::Run, 0.024, 0.053, 0.083, 0.018, 0.025, 0.00014},  // before: the same
        {false, kFull, "turn", Move::Turn, 0.022, 0.058, 0.132, 0.0095, 0.0065, 0.00014},  // before: the same
    };
    std::unique_ptr<MovingFigure> f;
    for (const Case& c : kCases) {
        if (&c == kCases || c.skinned != (&c - 1)->skinned || c.form != (&c - 1)->form) f = std::make_unique<MovingFigure>(c.skinned, c.form);
        if (!jage::test::require_graphics_device(f->dev, "ambient occlusion")) return;
        JAGE_CHECK(f->ok);
        if (!f->ok) { std::printf("    %s\n", f->error.c_str()); return; }
        const MovingFigure::Error e = f->against_held(c.move, 24);
        std::printf("    %s, %s, %s: body %.4f, off %.4f, jumping %.4f; floor %.4f, off %.4f; at rest %.5f a frame (%zu and %zu pixels)\n", c.skinned ? "skinned" : "rigid",
                    std::string(rn::ambient_occlusion_form_name(c.form)).c_str(), c.name, e.body, e.body_bad, e.body_jump, e.floor, e.floor_bad, e.rest, e.body_pixels, e.floor_pixels);
        JAGE_CHECK(e.body_pixels > 500 && e.floor_pixels > 1000);
        JAGE_CHECK(e.body < c.body && e.body_bad < c.body_bad && e.body_jump < c.body_jump);
        JAGE_CHECK(e.floor < c.floor && e.floor_bad < c.floor_bad && e.rest < c.rest);
    }
}

namespace {
// A cube of 1.5 m that rises a metre a second, turns 45 degrees a second and falls back every two, before a camera that stands still.
// The ambient light alone falls on it, from a dim sky over a bright horizon and ground.
struct RisingCube {
    static constexpr std::uint32_t kWidth = 480, kHeight = 360;
    static constexpr std::uint64_t kCube = 0x7A0B0001, kFloor = 0x7A0B0002, kGrey = 0x7A0B0003;
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::AmbientOcclusionFeature* feature = nullptr;
    rn::RenderSettings settings;
    jage::ecs::Entity cube;
    std::string error;
    bool ok = false;

    explicit RisingCube(rn::AmbientOcclusionForm form) {
        dev = jage::test::try_create_native_device("ao-rising", true);
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error)) return;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        rn::GpuMaterial m;
        m.sampler = renderer->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        m.smoothness = 0;
        renderer->bind_material(kGrey, renderer->materials().add("ao-rising/grey", m, "Lit", false, false));
        renderer->bind_mesh(kFloor, renderer->meshes().add_primitive("ao-rising/floor", rn::make_plane(60, 1)));
        renderer->bind_mesh(kCube, renderer->meshes().add_primitive("ao-rising/cube", rn::make_cube(1)));
        for (const std::uint64_t mesh : {kFloor, kCube}) {
            cube = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<rn::MeshRenderer>(cube)->mesh.id = mesh;
            world.get<rn::MeshRenderer>(cube)->material.id = kGrey;
        }
        world.get<jage::scene::Transform>(cube)->scale = {1.5f, 1.5f, 1.5f};
        rn::Environment& env = *world.get<rn::Environment>(world.create<jage::scene::Transform, rn::Environment>());
        env.ambient_mode = rn::AmbientMode::Trilight;
        env.ambient_sky_color = {0.00006f, 0.00006f, 0.00006f, 1};
        env.ambient_equator_color = env.ambient_ground_color = {0.0003f, 0.0003f, 0.0003f, 1};
        env.reflection_intensity = 0;
        const jage::ecs::Entity camera = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(camera)->position = {-1.28f, 2.84f, 6.8f};
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-9, -10.5f, 0);
        rn::Camera& c = *world.get<rn::Camera>(camera);
        c.fov = 30; c.near_plane = 0.1f; c.far_plane = 1000; c.msaa = 1; c.main = true; c.post_processing = false;
        c.clear_flags = rn::CameraClearFlags::SolidColor; c.clear_color = {0, 0, 0, 1};
        c.exposure_mode = rn::ExposureMode::Fixed; c.ev100 = 5;
        rn::AmbientOcclusionSettings ao;
        ao.max_form = form;
        auto f = std::make_unique<rn::AmbientOcclusionFeature>(ao);
        feature = f.get();
        renderer->add_feature(std::move(f));
        settings = rn::test_scene_settings();
        settings.display_transform = rn::TonemappingMode::None;
        settings.width = kWidth; settings.height = kHeight; settings.msaa = 1; settings.ambient_occlusion = form;
        ok = true;
    }
    void pose(double seconds) {
        jage::scene::Transform& at = *world.get<jage::scene::Transform>(cube);
        at.position = {0, 0.75f + static_cast<float>(std::fmod(seconds, 2.0)), 0};
        at.rotation = rn::quat_from_euler_degrees(0, static_cast<float>(45.0 * seconds), 0);
    }
    bool draw(std::uint32_t view, std::vector<float>& out) {
        rn::RenderSettings s = settings;
        s.debug_view = view;
        world.advance_tick();
        return renderer->render_to_float(world, s, out, error);
    }
};
}  // namespace

JAGE_TEST(aogpu, the_sides_of_a_cube_that_rises_and_turns_show_no_dashes) {
    Jobs jobs;
    struct Run { double hertz, from; int shown[4]; };
    constexpr Run kRuns[] = {{60, 1.905, {7, 8, 14, 23}}, {5, 0.01, {1, 4, 7, 12}}};  // it falls back in picture 6 and in picture 10
    constexpr double kDark = 0.1;  // the share of its light a pixel may miss against the same pose at rest: a dash misses 0.31 to 0.38
    for (const rn::AmbientOcclusionForm form : {rn::AmbientOcclusionForm::Full, rn::AmbientOcclusionForm::Half}) {
        RisingCube c(form);
        if (!jage::test::require_graphics_device(c.dev, "ambient occlusion")) return;
        JAGE_CHECK(c.ok);
        if (!c.ok) { std::printf("    %s\n", c.error.c_str()); return; }
        for (const Run& r : kRuns) {
            std::vector<float> moving[4], px;
            bool drawn = true;
            c.feature->reset_history();
            for (int k = 0, at = 0; k <= r.shown[3]; ++k) {
                c.pose(r.from + k / r.hertz);
                drawn = c.draw(0, px) && drawn;
                if (k == r.shown[at]) moving[at++] = px;
            }
            for (int n = 0; n < 4; ++n) {
                std::vector<float> fresh, rest, normal;
                c.pose(r.from + r.shown[n] / r.hertz);
                c.feature->reset_history();
                drawn = c.draw(0, fresh) && drawn;
                for (int k = 0; k < 24; ++k) drawn = c.draw(0, rest) && drawn;
                drawn = c.draw(2, normal) && drawn;
                JAGE_CHECK(drawn);
                if (!drawn) { std::printf("    %s\n", c.error.c_str()); return; }
                std::size_t sides = 0, dark = 0;
                double most = 0, noise = 0;
                for (std::size_t i = 1; i < normal.size(); i += 4) {
                    if (std::fabs(normal[i] - 0.5f) > 0.01f || rest[i] <= 0) continue;  // the ground and the top face up, behind them it is black
                    const double all = static_cast<double>(rest[i]), missing = 1 - static_cast<double>(moving[n][i]) / all;
                    ++sides;
                    dark += missing > kDark ? 1u : 0u;
                    most = std::max(most, missing);
                    noise = std::max(noise, 1 - static_cast<double>(fresh[i]) / all);
                }
                std::printf("    form %s, %.0f pictures a second, picture %d: %zu of %zu side pixels darker by %.2f, the darkest by %.3f; one picture alone at rest %.3f\n",
                            std::string(rn::ambient_occlusion_form_name(form)).c_str(), r.hertz, r.shown[n], dark, sides, kDark, most, noise);
                JAGE_CHECK(sides > 20000 && noise < kDark);
                JAGE_CHECK(dark <= (form == rn::AmbientOcclusionForm::Full ? 0u : 24u));  // one slice a picture is a noisier new value
            }
        }
    }
}
