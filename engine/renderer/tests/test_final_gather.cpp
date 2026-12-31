#include "jage/renderer/scene_clipmap_scene.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage_gi_setup.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;
namespace rg = jage::rendergraph;
namespace r = jage::rhi;
namespace json = jage::core::json;

JAGE_TEST(gi, gather_overlays_keep_the_opaque_capture_lit) {
    rn::RenderSettings s;
    for (unsigned view : {42u, 43u, 44u, 45u}) {
        s.debug_view = view;
        JAGE_CHECK(rn::shader_debug_view(s) == (view == 45 ? 45u : 0u));
    }
}

JAGE_TEST(gi, final_gather_settings_round_trip_and_refuse_invalid_values) {
    rn::RenderSettings settings;
    const json::Object keys{{"final_gather", "medium"}, {"final_gather_distance", 32.0}, {"final_gather_thickness", 0.125},
                            {"final_gather_temporal", false}, {"final_gather_split", true}, {"final_gather_samples", 2}};
    std::vector<std::string> issues;
    rn::render_settings_from_json(json::Value(keys), settings, issues);
    for (const auto& issue : issues) std::printf("    %s\n", issue.c_str());
    JAGE_CHECK(issues.empty());
    const json::Value got = rn::render_settings_to_json(settings);
    for (const auto& [name, value] : keys) {
        const auto* v = got.find(name);
        JAGE_CHECK(v && json::write_line(*v) == json::write_line(value));
    }
    const json::Object invalid{{"final_gather", "low"}, {"final_gather_distance", "far"}, {"final_gather_thickness", true},
                               {"final_gather_temporal", 1}, {"final_gather_split", "no"}, {"final_gather_samples", 3}};
    for (const auto& [name, value] : invalid) {
        issues.clear();
        rn::render_settings_from_json(json::Object{{name, value}}, settings, issues);
        JAGE_CHECK(issues.size() == 1 && issues[0].starts_with("renderer: " + name + " takes "));
        JAGE_CHECK(json::write_line(rn::render_settings_to_json(settings)) == json::write_line(got));
    }
}

JAGE_TEST(gi, final_gather_registry_maps_the_settings_and_the_path_dependencies) {
    for (const std::string name : {"final_gather", "final_gather_distance", "final_gather_thickness", "final_gather_temporal", "final_gather_split", "final_gather_samples"}) {
        const auto* key = rn::find_render_feature_key("gi." + name);
        JAGE_CHECK(key && key->setting == name && key->sw == rn::SwitchKind::Settings);
    }
    const auto* key = rn::find_render_feature_key("gi.final_gather");
    JAGE_CHECK(key && key->states == "off|medium|high" && key->off == "off" && key->status == rn::OffStatus::Coherent);
    for (const auto* dependency : {"gi.scene_clipmap", "gi.bounce", "prepass.depth_normals"})
        JAGE_CHECK(key && key->depends.find(dependency) != std::string_view::npos);
}

// Every preset leaves the gather off with the bounce it reads; medium lowers the sample limit for a project that turns it on.
JAGE_TEST(gi, the_gather_is_off_in_every_preset_and_leaves_the_camera_sample_count_alone) {
    for (const auto tier : rn::kQualityTiers) {
        rn::RenderSettings settings;
        settings.msaa = 2;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier), settings, issues);
        JAGE_CHECK(issues.empty() && settings.msaa == 2 && settings.final_gather == rn::FinalGather::Off);
        JAGE_CHECK(settings.final_gather_samples == (tier == "medium" ? 4u : 8u));
    }
}

namespace {
struct GatherFrame {
    std::vector<std::string> passes;
    std::uint32_t still = 0;
    bool pyramid = false;
    bool split = false;

    bool has(std::string_view pass) const { return std::find(passes.begin(), passes.end(), pass) != passes.end(); }

    bool draw(r::Device& dev, rn::Renderer& renderer, jage::ecs::World& world, const rn::RenderSettings& settings) {
        r::TextureDesc td;
        td.width = settings.width;
        td.height = settings.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "jage-gi-test";
        const r::TextureHandle target = dev.create_texture(td);
        if (!target.valid()) return false;
        rg::Graph graph(dev);
        world.advance_tick();
        dev.begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, r::ResourceState::Common, td.name);
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, r::ResourceState::Common);
        const bool ok = graph.compile();
        if (ok) graph.execute();
        dev.end_frame();
        dev.wait_idle();
        passes.clear();
        for (const auto& p : graph.frame_data().passes) if (!p.culled) passes.push_back(p.name);
        pyramid = renderer.stats().depth_pyramid;
        split = renderer.stats().forward_split;
        still = renderer.still_frames();
        graph.release();
        dev.destroy(target);
        return ok && r::gpu_error_text(dev).empty();
    }
};

void check_gather(bool high, bool transparent) {
    if (high && r::native_backend() != r::Backend::Metal) return;
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("jage-final-gather", true);
    if (!jage::test::require_graphics_device(dev, "final gather") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    rn::Renderer renderer(*dev);
    jage::ecs::World world;
    rn::TestScene test;
    rn::GiScene scene;
    std::string error;
    if (!renderer.init(error) || !(transparent ? rn::build_test_scene(renderer, world, test, error) :
                                rn::build_gi_scene(renderer, world, rn::GiSceneKind::Bleed, scene, error))) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const auto camera_id = transparent ? test.camera : scene.camera;
    auto* camera = world.get<rn::Camera>(camera_id);
    JAGE_CHECK(camera != nullptr);
    if (!camera) return;
    camera->msaa = 4;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 160;
    s.height = 90;
    s.msaa = high ? 4u : 1u;
    s.depth_normals_prepass = true;
    s.scene_clipmap = high ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Medium;
    s.gi_bounce = rn::GiBounce::Pixel;
    s.dynamic_gi = transparent;
    s.opaque_downsampling = 2;
    std::vector<std::string> issues;
    rn::render_settings_from_json(json::Object{{"final_gather", high ? "high" : "medium"}, {"final_gather_samples", high ? 8 : 1}}, s, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(renderer.forward_samples(s, *camera) == s.msaa);
    std::uint32_t built = 0;  // the gather starts once the clipmap's coarsest level is in the picture in full
    const bool settled = rn::settle_clipmap(renderer, world, s, 3600, built, error);
    if (!settled) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(settled);
    GatherFrame active;
    JAGE_CHECK(active.draw(*dev, renderer, world, s));
    std::printf("    %s %ux, transparent draws %u, still frames %u, passes", high ? "high" : "medium", s.msaa, renderer.stats().transparent_draws, active.still);
    for (const auto& p : active.passes) std::printf(" %s", p.c_str());
    std::printf("\n");
    JAGE_CHECK((renderer.stats().transparent_draws > 0) == transparent);
    JAGE_CHECK(renderer.stats().final_gather == s.final_gather && renderer.stats().final_gather_reason == "screen");
    JAGE_CHECK(active.pyramid && active.still == (high ? 128u : 192u));
    JAGE_CHECK(active.split == transparent);
    auto next = active.passes.cbegin();
    const auto follows = [&](std::string_view name) {
        next = std::find(next, active.passes.cend(), name);
        if (next == active.passes.cend()) return false;
        ++next;
        return true;
    };
    JAGE_CHECK(follows("gi-trace") && follows("gi-temporal") && follows("gi-spatial-0") && follows("gi-spatial-1") && follows("gi-spatial-2") && follows("gi-upsample"));
    JAGE_CHECK(follows(transparent ? "forward-opaque" : "forward") && follows("gi-capture"));
    JAGE_CHECK(follows("gi-capture-1") && follows("gi-capture-2") && active.has("gi-capture-3") == high);
    if (transparent) JAGE_CHECK(follows("forward-transparent"));
    JAGE_CHECK(!active.has("copy-color-4x-box") && !active.has("copy-color-bilinear"));
    if (!high) {
        s.msaa = 4;
        JAGE_CHECK(renderer.forward_samples(s, *world.get_read<rn::Camera>(camera_id)) == 4);
        GatherFrame capped;
        JAGE_CHECK(capped.draw(*dev, renderer, world, s));
        JAGE_CHECK(renderer.stats().final_gather == rn::FinalGather::Off && renderer.stats().final_gather_reason == "sample limit");
        JAGE_CHECK(!capped.has("gi-trace") && !capped.has("gi-capture") && !capped.split);
        JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Medium);
    }
    s.dynamic_gi = false;
    if (!transparent) world.get<rn::Environment>(scene.environment)->dynamic_gi = false;
    s.msaa = 1;
    GatherFrame inactive;
    JAGE_CHECK(inactive.draw(*dev, renderer, world, s));
    JAGE_CHECK(!inactive.has("gi-trace") && !inactive.has("gi-capture") && !inactive.split);
    JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
}
}

JAGE_TEST(gigpu, final_gather_medium_uses_one_sample_and_falls_back_at_four) {
    check_gather(false, false);
}

JAGE_TEST(gigpu, final_gather_high_captures_before_transparent_draws) {
    check_gather(true, true);
}

JAGE_TEST(gigpu, final_gather_adds_red_light_to_the_white_floor_beside_the_sunlit_wall) {
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("jage-final-gather-bleed", true);
    if (!jage::test::require_graphics_device(dev, "final gather bleed") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    rn::Renderer renderer(*dev);
    jage::ecs::World world;
    rn::GiScene scene;
    std::string error;
    if (!renderer.init(error) || !rn::build_gi_scene(renderer, world, rn::GiSceneKind::Bleed, scene, error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 160;
    settings.height = 90;
    settings.msaa = 1;
    settings.post_effects = false;
    settings.depth_normals_prepass = true;
    settings.scene_clipmap = rn::SceneClipmapTier::Medium;
    const auto& camera = *world.get_read<rn::Camera>(scene.camera);
    const auto& point = scene.desc.points.front();
    const auto& p = point.position;
    const auto screen = rn::world_to_screen_point(camera, rn::Extractor::world_matrix(world, scene.camera), settings.width, settings.height,
                                                 {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])});
    const bool visible = screen.z > 0 && screen.x >= 0 && screen.x < 160 && screen.y >= 0 && screen.y < 90;
    JAGE_CHECK(visible && renderer.forward_samples(settings, camera) == 1);
    if (!visible) return;
    const auto x = static_cast<std::uint32_t>(screen.x), y = static_cast<std::uint32_t>(screen.y);
    const std::size_t pixel = (static_cast<std::size_t>(y) * settings.width + x) * 4;
    const auto reference = rn::gi_reference(scene.desc, point);
    JAGE_CHECK(reference[0] > reference[1] && reference[1] > 0);
    double ratios[2]{};
    for (unsigned on = 0; on < 2; ++on) {
        settings.gi_bounce = on ? rn::GiBounce::Pixel : rn::GiBounce::Off;
        std::vector<std::string> issues;
        rn::render_settings_from_json(json::Object{{"final_gather", on ? "medium" : "off"}}, settings, issues);
        JAGE_CHECK(issues.empty());
        std::uint32_t warm = 0;
        std::vector<float> rgba;
        if (!rn::jage_gi_test::settle(renderer, world, settings, 900, warm, error) ||
            !rn::gi_scene_run(renderer, world, scene, settings, 128, false, error) ||
            !renderer.render_to_float(world, settings, rgba, error) || rgba.size() <= pixel + 2) {
            std::printf("    %s\n", error.c_str());
            JAGE_CHECK(false);
            return;
        }
        JAGE_CHECK(renderer.stats().final_gather == settings.final_gather);
        JAGE_CHECK(rgba[pixel + 1] > 0);
        if (rgba[pixel + 1] <= 0) return;
        ratios[on] = static_cast<double>(rgba[pixel]) / static_cast<double>(rgba[pixel + 1]);
        std::printf("    %s pixel %u,%u, %s RGB %.6f %.6f %.6f, red/green %.6f, CPU indirect red/green %.6f\n",
                    point.name.c_str(), x, y, on ? "on" : "off", static_cast<double>(rgba[pixel]), static_cast<double>(rgba[pixel + 1]),
                    static_cast<double>(rgba[pixel + 2]), ratios[on], reference[0] / reference[1]);
    }
    JAGE_CHECK(ratios[1] > ratios[0]);
}

namespace {
// The red panel's side face, one to four pixels wide, has to be red in every pixel whose centre lies on it, also where no traced texel shows it.
void check_side_face(const jage::ecs::World& world, const rn::GiScene& scene, const std::vector<std::uint8_t>& image, std::uint32_t width, std::uint32_t height) {
    const rn::GiBox& panel = scene.desc.boxes[1];
    const auto* camera = world.get_read<rn::Camera>(scene.camera);
    const auto pose = rn::Extractor::world_matrix(world, scene.camera);
    constexpr double kInside = 0.005;
    std::uint32_t on = 0, wrong = 0;
    for (std::uint32_t y = 0; y < height; ++y) for (std::uint32_t x = 0; x < width; ++x) {
        const auto ray = rn::screen_point_to_ray(*camera, pose, width, height, {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
        if (ray.direction.x >= 0) continue;
        const double t = (panel.hi[0] - static_cast<double>(ray.origin.x)) / static_cast<double>(ray.direction.x);
        const double at_y = static_cast<double>(ray.origin.y) + t * static_cast<double>(ray.direction.y), at_z = static_cast<double>(ray.origin.z) + t * static_cast<double>(ray.direction.z);
        if (t <= 0 || at_y < panel.lo[1] + kInside || at_y > panel.hi[1] - kInside || at_z < panel.lo[2] + kInside || at_z > panel.hi[2] - kInside) continue;
        const std::uint8_t* c = &image[(static_cast<std::size_t>(y) * width + x) * 4];
        ++on;
        if (c[0] > 100 && c[0] > 2 * c[1] && c[0] > 2 * c[2]) continue;
        if (wrong++ < 4) std::printf("    side face pixel %u,%u is %u %u %u\n", x, y, c[0], c[1], c[2]);
    }
    std::printf("    %u pixels on the panel's side face, %u not red\n", on, wrong);
    JAGE_CHECK(on > 40 && wrong == 0);
}
void check_gi_reference(const char* name, rn::GiSceneKind kind, rn::SceneClipmapTier tier) {
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("jage-gi-still", true);
    if (!jage::test::require_graphics_device(dev, "GI still") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    const auto backend = dev->capabilities().backend;
    if (tier == rn::SceneClipmapTier::High && backend != r::Backend::Metal) return;
    rn::Renderer renderer(*dev);
    jage::ecs::World world;
    rn::GiScene scene;
    std::string error;
    if (!renderer.init(error) || !rn::build_gi_scene(renderer, world, kind, scene, error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const bool high = tier == rn::SceneClipmapTier::High;
    const bool low = tier == rn::SceneClipmapTier::Low;
    auto s = rn::test_scene_settings();
    s.width = 160;
    s.height = 90;
    s.msaa = 1;
    s.scene_clipmap = tier;
    s.gi_bounce = rn::GiBounce::Pixel;
    s.depth_normals_prepass = !low;
    std::uint32_t settled = 0;
    if (!rn::jage_gi_test::settle(renderer, world, s, 900, settled, error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    std::vector<std::string> issues;
    rn::render_settings_from_json(json::Object{{"final_gather", low ? "off" : high ? "high" : "medium"}}, s, issues);
    JAGE_CHECK(issues.empty());
    const auto draw = [&](std::vector<std::uint8_t>& image) {
        renderer.reset_history();
        for (std::uint32_t i = 0; i < (low ? 1u : high ? 128u : 192u); ++i) {
            world.advance_tick();
            if (!renderer.render_to_image(world, s, image, error)) return false;
        }
        return true;
    };
    std::vector<std::uint8_t> image, ref;
    if (!draw(image)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const auto& st = renderer.stats();
    std::printf("    %s settled in %u frames, %s %ux%u\n", name, settled, std::string(rn::final_gather_name(st.final_gather)).c_str(), st.gi_trace_width, st.gi_trace_height);
    JAGE_CHECK(st.final_gather == s.final_gather && st.gi_history_used == !low);
    JAGE_CHECK(st.gi_trace_width == (low ? 0u : high ? 80u : 40u) && st.gi_trace_height == (low ? 0u : high ? 45u : 23u));
    JAGE_CHECK(renderer.scene_clipmap() && renderer.scene_clipmap()->stats().light_bricks == 0);
    if (st.final_gather != s.final_gather || (!low && !st.gi_history_used)) return;
    if (kind == rn::GiSceneKind::Box && !high && !low && backend == r::Backend::Metal) {
        std::vector<std::uint8_t> again;
        JAGE_CHECK(draw(again) && image == again);
    }
    if (kind == rn::GiSceneKind::Bleed) check_side_face(world, scene, image, s.width, s.height);
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/" + name + std::string(r::reference_suffix(backend)) + ".rgba";
    if (jage::test::load_reference(file, image, ref, rn::owns_reference(backend))) {
        const auto diff = r::compare_reference(image, ref, 4);
        if (diff) std::printf("    %zu bytes outside tolerance\n", diff);
        JAGE_CHECK(diff == 0);
    }
}
}  // namespace

JAGE_TEST(gigpu, gi_bleed_still) { check_gi_reference("gi-bleed", rn::GiSceneKind::Bleed, rn::SceneClipmapTier::Medium); }
JAGE_TEST(gigpu, gi_box_still) { check_gi_reference("gi-box", rn::GiSceneKind::Box, rn::SceneClipmapTier::Medium); }
JAGE_TEST(gigpu, gi_emissive_still) { check_gi_reference("gi-emissive", rn::GiSceneKind::Emissive, rn::SceneClipmapTier::Medium); }
JAGE_TEST(gigpu, gi_box_low_still) { check_gi_reference("gi-box-low", rn::GiSceneKind::Box, rn::SceneClipmapTier::Low); }
JAGE_TEST(gigpu, gi_box_high_still) { check_gi_reference("gi-box-high", rn::GiSceneKind::Box, rn::SceneClipmapTier::High); }

JAGE_TEST(gigpu, final_gather_probe_checks_both_paths) {
    if (r::native_backend() != r::Backend::Metal) return;
    if (!jage::test::require_native_backend("GI scene probe")) return;
    const auto probes = jage::core::probes();
    const auto it = std::find_if(probes.begin(), probes.end(), [](const auto& p) { return p.name == "renderer/final-gather"; });
    JAGE_CHECK(it != probes.end());
    if (it != probes.end()) JAGE_CHECK(jage::core::run_probe(*it).ok);
}

// The low shader profile compiles no gather: a project that asks for it gets the cells and the reason.
JAGE_TEST(gigpu, the_low_shader_profile_runs_no_gather_and_names_why) {
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{jage::shaders::default_profile()};
    jage::shaders::set_default_profile("low");
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("jage-final-gather-low", true);
    if (!jage::test::require_graphics_device(dev, "final gather") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    if (!rn::runs_low_profile(dev->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    rn::Renderer renderer(*dev);
    jage::ecs::World world;
    rn::GiScene scene;
    std::string error;
    const bool built = renderer.init(error) && rn::build_gi_scene(renderer, world, rn::GiSceneKind::Bleed, scene, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    if (!built) return;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 160;
    s.height = 90;
    s.msaa = 1;
    s.depth_normals_prepass = true;
    s.scene_clipmap = rn::SceneClipmapTier::Medium;
    s.gi_bounce = rn::GiBounce::Pixel;
    s.final_gather = rn::FinalGather::Medium;
    GatherFrame frame;
    JAGE_CHECK(frame.draw(*dev, renderer, world, s));
    JAGE_CHECK(renderer.stats().final_gather == rn::FinalGather::Off && renderer.stats().final_gather_reason == "low shader profile");
    JAGE_CHECK(!frame.has("gi-trace") && !frame.has("gi-capture"));
}

// Four samples a pixel: a pixel a triangle covers without its centre shades the world position of the centre, a place past the triangle's edge.
// A floor seen at one degree ends 30 m away before the sky, and a slab's shadow lies only where the floor's plane goes on behind that edge.
namespace {
enum class Wear { Lit, Graph, Through };

// Adds sg_light_translucency at the fragment's own place to the emission, towards a viewer along +z in full.
bool add_light_through(jage::shadergraph::Graph& g, std::string& error) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    json::Object world_space, call;
    world_space.emplace_back("space", json::Value("world"));
    call.emplace_back("function", json::Value("EdgeLightThrough"));
    call.emplace_back("source_type", json::Value("string"));
    call.emplace_back("body", json::Value("Out = sg_light_translucency(PositionWS, float3(0.0, 0.0, 1.0), -3.0, 1.0, 1.0, 0.0, 1.0);"));
    for (const int id : {0, 1}) {
        json::Object port;
        port.emplace_back("id", json::Value(static_cast<std::int64_t>(id)));
        port.emplace_back("name", json::Value(id == 0 ? "PositionWS" : "Out"));
        port.emplace_back("type", json::Value("vector3"));
        call.emplace_back(id == 0 ? "inputs" : "outputs", json::Value(json::Array{json::Value(std::move(port))}));
    }
    std::string position, function, emission;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.Emission") emission = b;
    return sg::add_node(g, "Position", 0, 0, json::Value(std::move(world_space)), position, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(call)), function, error)
        && (!emission.empty() || sg::add_block(g, "SurfaceDescription.Emission", emission, error)) && sg::connect(g, position, 0, function, 0, error) && sg::connect(g, function, 1, emission, 0, error);
}

// The boxes' materials replaced by a plain Lit shader graph's, or by one that adds the light through a thin surface, whose shadow the lit pass takes over.
bool wear_a_graph(rn::Renderer& renderer, jage::ecs::World& world, bool through, std::string& error) {
    namespace sg = jage::shadergraph;
    sg::Graph g = sg::new_graph("edge-position", sg::TargetMaterial::Lit);
    if (through && !add_light_through(g, error)) return false;
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_graph_material(renderer.materials(), renderer.textures(), "edge-position/graph", g, "edge-position/graph", sg::default_material(g, "edge-position/graph", "edge-position/graph"), {}, sg::GenerateOptions{}, issues);
    if (!issues.empty()) error = issues.front();
    if (index == 0 || !issues.empty()) return false;
    jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
    for (jage::ecs::ChunkView& v : q.chunks())
        for (const rn::MeshRenderer& mr : v.get<rn::MeshRenderer>()) renderer.bind_material(mr.material.id, index);
    return true;
}

void far_edge_case(jage::rhi::Device& device, Wear wear) {
    rn::GiSceneDesc d;
    const auto box = [&d](const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
        rn::GiBox b;
        b.lo = lo;
        b.hi = hi;
        d.boxes.push_back(b);
    };
    box({-20, -0.2, -30}, {20, 0, 2});
    // the sun comes down at 45 degrees along -z: this slab's shadow on the floor's plane lies from 0.5 to 3.2 m past the edge
    box({-3, 3, -30}, {3, 3.2, -27.5});
    // and this one's on the floor itself, 8.5 to 10.2 m away: the proof that the sun casts shadows here
    box({4, 3, -7}, {6, 3.2, -5.5});
    d.sun = true;
    d.sun_pitch = -45;
    d.sun_yaw = 0;
    d.eye = {0, 1, 0};
    rn::Renderer renderer(device);
    jage::ecs::World world;
    rn::GiScene scene;
    std::string error;
    if (!renderer.init(error) || !rn::build_gi_scene(renderer, world, d, scene, error) || (wear != Wear::Lit && !wear_a_graph(renderer, world, wear == Wear::Through, error))) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    world.get<rn::Camera>(scene.camera)->msaa = 4;
    auto s = rn::test_scene_settings();
    s.width = 640;
    s.height = 360;
    s.msaa = 4;
    s.post_effects = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    const std::uint32_t samples = renderer.forward_samples(s, *world.get_read<rn::Camera>(scene.camera));
    if (samples != 4) {
        std::printf("    not run: the device draws %u samples a pixel\n", samples);
        return;
    }
    std::vector<float> rgba;
    const auto at = [&](std::uint32_t x, std::uint32_t y) {
        const float* p = &rgba[(std::size_t{y} * s.width + x) * 4];
        return static_cast<double>(p[0] + p[1] + p[2]) / 3.0;
    };
    const auto columns = [&](std::uint32_t row, std::uint32_t from, std::uint32_t to, bool both) {
        double sum = 0;
        for (std::uint32_t dx = from; dx <= to; ++dx) sum += both ? at(320 + dx, row) + at(319 - dx, row) : at(320 + dx, row);
        return sum / static_cast<double>((to - from + 1) * (both ? 2u : 1u));
    };
    double worst = 1e9;
    // 1.5 cm of height move the edge by an eighth of a pixel: eight heights pass it through every place in a pixel
    for (std::uint32_t k = 0; k < 8; ++k) {
        world.get<jage::scene::Transform>(scene.camera)->position.y = 1.0f + 0.015f * static_cast<float>(k);
        bool drawn = true;
        for (std::uint32_t frame = 0; frame < 4 && drawn; ++frame) {
            world.advance_tick();
            drawn = renderer.render_to_float(world, s, rgba, error) && rgba.size() == std::size_t{s.width} * s.height * 4;
        }
        if (!drawn) {
            std::printf("    %s\n", error.c_str());
            JAGE_CHECK(false);
            return;
        }
        if (k == 0) {
            const double shaded = at(320 + 137, 180 + 27), lit = at(320 - 137, 180 + 27);
            std::printf("    %s: under the near slab %.5f, beside it %.5f\n", wear == Wear::Lit ? "Lit" : wear == Wear::Graph ? "graph" : "graph with light through it", shaded, lit);
            JAGE_CHECK(lit > 0 && shaded < 0.5 * lit);
        }
        // the edge's row where no shadow lies past it, 55 to 75 pixels off the middle: the first that holds a fiftieth of the floor's light
        std::uint32_t edge = 0;
        for (std::uint32_t row = 176; row < 200 && edge == 0; ++row)
            if (columns(row, 55, 75, true) > 0.02 * columns(230, 55, 75, true)) edge = row;
        JAGE_CHECK(edge != 0);
        if (edge == 0) return;
        const double beside = (columns(edge, 55, 75, true) + columns(edge + 1, 55, 75, true)) / columns(edge + 4, 55, 75, true);
        const double before = (columns(edge, 0, 18, true) + columns(edge + 1, 0, 18, true)) / columns(edge + 4, 0, 18, true);
        std::printf("    eye at %.3f m: edge in row %u; its two rows over a full one, beside the shadow %.4f, before it %.4f, ratio %.4f\n", 1.0 + 0.015 * k, edge, beside, before, before / beside);
        worst = std::min(worst, before / beside);
    }
    JAGE_CHECK(worst >= 0.95);
}
}  // namespace

JAGE_TEST(lit, a_floors_far_edge_at_four_samples_is_not_shaded_by_a_shadow_that_lies_past_the_edge) {
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("lit-edge-position", true);
    if (!jage::test::require_graphics_device(dev, "edge position")) return;
    for (const Wear wear : {Wear::Lit, Wear::Graph, Wear::Through}) far_edge_case(*dev, wear);
}
