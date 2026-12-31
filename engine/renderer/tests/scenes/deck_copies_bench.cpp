// source: own, manual 15 "Bench scenes"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {
namespace sg = shadergraph;
using core::BenchOutcome;
using core::BenchSession;
using core::json::Value;

std::uint32_t graph_reader(Renderer& renderer, std::string_view kind, std::string& error) {
    sg::Graph graph = sg::new_graph("deck-copy-bench", sg::TargetMaterial::Unlit);
    if (!sg::set_target(graph, "surface", Value("transparent"), error) || !sg::set_target(graph, "render_face", Value("both"), error)) return 0;
    std::string node, block;
    if (!sg::add_node(graph, kind, 0, 0, Value(core::json::Object{}), node, error)) return 0;
    for (const std::string& id : graph.fragment_blocks) if (graph.find_node(id)->setting("descriptor") == "SurfaceDescription.BaseColor") block = id;
    if (block.empty() && !sg::add_block(graph, "SurfaceDescription.BaseColor", block, error)) return 0;
    if (!sg::connect(graph, node, 1, block, 0, error)) return 0;
    const std::string key = "deck-copy-bench/" + std::string(kind);
    const Value material = sg::default_material(graph, key, key);
    std::vector<std::string> issues;
    const std::uint32_t index = add_graph_material(renderer.materials(), renderer.textures(), key, graph, key, material, {}, sg::GenerateOptions{}, issues);
    if (!issues.empty()) error = issues.front();
    return issues.empty() ? index : 0;
}

BenchOutcome run_deck_copies(BenchSession& session, const void*, std::string& error) {
    const std::string_view mode = session.text("copies");
    if (mode != "off" && mode != "depth" && mode != "both") { error = "copies takes off, depth or both"; return BenchOutcome::BadInput; }
    const jobs::ScopedStart pool;
    BenchOutcome outcome = BenchOutcome::Failed;
    std::unique_ptr<rhi::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    if (dev->capabilities().backend == rhi::Backend::Vulkan) { error = "the low shader profile uses constant-buffer tables unavailable on Vulkan"; return BenchOutcome::Unsupported; }
    const std::string previous = shaders::default_profile();
    struct Restore { std::string profile; ~Restore() { shaders::set_default_profile(profile); } } restore{previous};
    shaders::set_default_profile("low");
    Renderer renderer(*dev);
    if (!renderer.init(error)) return BenchOutcome::Failed;
    link_renderer_components();
    scene::link_builtin_components();
    const float uv[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const ParticleQuad quad = make_particle_quad({0, 0, 0}, 1, 1, uv, uv, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("deck-copy-bench/quad", quad.vertices, quad.indices);
    MaterialAsset opaque;
    opaque.shader = "Unlit";
    opaque.surface.base_color = {1, 0, 0, 1};
    std::vector<std::string> issues;
    const std::uint32_t red = add_material_asset(renderer.materials(), renderer.textures(), "deck-copy-bench/red", opaque, {}, issues);
    const std::uint32_t depth = graph_reader(renderer, "SceneDepth", error);
    const std::uint32_t colour = graph_reader(renderer, "SceneColor", error);
    if (mesh == 0 || red == 0 || depth == 0 || colour == 0 || !issues.empty()) { if (error.empty()) error = "deck copy bench materials did not load"; return BenchOutcome::Failed; }

    ecs::World world;
    std::uint64_t id = 1;
    const auto place = [&](float y, float z, float sx, float sy, std::uint32_t material) {
        const ecs::Entity entity = world.create<scene::Transform, MeshRenderer>();
        scene::Transform* transform = world.get<scene::Transform>(entity);
        transform->position = {0, y, z}; transform->scale = {sx, sy, 1};
        MeshRenderer* draw = world.get<MeshRenderer>(entity);
        draw->mesh.id = id++; draw->material.id = id++;
        renderer.bind_mesh(draw->mesh.id, mesh);
        renderer.bind_material(draw->material.id, material);
    };
    place(2.5f, -2, 8, 5, red);
    place(0, 0, 8, 8, depth);
    place(0, 0.01f, 8, 8, colour);
    const ecs::Entity camera = world.create<scene::Transform, Camera>();
    world.get<scene::Transform>(camera)->position = {0, 0, 5};
    Camera* view = world.get<Camera>(camera);
    view->fov = 60; view->clear_flags = CameraClearFlags::SolidColor; view->clear_color = {0, 0, 0, 1};
    world.advance_tick();

    const Value project(core::json::Object{}), profile(core::json::Object{});
    QualityRequest request;
    request.project_settings = &project; request.profile_settings = &profile; request.profile = "deck";
    const QualityResolution resolved = resolve_quality(request);
    if (!resolved.issues.empty() || resolved.tier != "deck" || !resolved.settings.requires_depth_texture || !resolved.settings.requires_opaque_texture) {
        error = "deck tier did not enable camera copies"; return BenchOutcome::Failed;
    }
    RenderSettings settings = resolved.settings;
    settings.width = session.setup().width; settings.height = session.setup().height;
    settings.shadows = false; settings.post = false; settings.metal_quad_guard = false;
    settings.requires_depth_texture = mode != "off";
    settings.requires_opaque_texture = mode == "both";
    session.fact("copies", Value(std::string(mode)));
    return run_bench_frames(session, *dev, renderer, world, settings, {}, error);
}

constexpr core::BenchParameter kDeckCopyParameters[] = {
    {"copies", "both", "off: no camera copies; depth: depth only; both: depth and opaque colour"},
};
}  // namespace
}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/deck-copies",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "deck tier camera copy cost for transparent Scene Depth and Scene Color graphs in the low shader profile",
    .steps = 240,
    .warmup = 30,
    .width = 1280,
    .height = 800,
    .parameters = jage::renderer::kDeckCopyParameters,
    .run = &jage::renderer::run_deck_copies,
});
