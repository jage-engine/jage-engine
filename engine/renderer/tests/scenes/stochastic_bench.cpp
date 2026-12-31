// source: wellons2018, own, manual 15 "Stochastic sampling"
#include <cstdint>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {

assets::Image stochastic_ground_texture() {
    constexpr std::uint32_t kSide = 256, kCell = 32;
    const auto hash = [](std::uint32_t v) {
        v ^= v >> 16; v *= 0x7FEB352Du; v ^= v >> 15; v *= 0x846CA68Bu; v ^= v >> 16;
        return v;
    };
    assets::Image img;
    img.width = img.height = kSide; img.format = assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(kSide) * kSide * 4);
    for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) {
        const std::uint32_t h = hash((x / kCell) * 977u + (y / kCell) * 131u + 7u);
        std::uint32_t r = 96 + (h & 63u), g = 80 + ((h >> 6) & 47u), b = 56 + ((h >> 12) & 31u);
        const std::uint32_t cx = (x / kCell) * kCell + 4 + ((h >> 18) & 23u), cy = (y / kCell) * kCell + 4 + ((h >> 23) & 23u);
        const std::uint32_t dx = x > cx ? x - cx : cx - x, dy = y > cy ? y - cy : cy - y;
        if (dx * dx + dy * dy < 20u) { r = 220; g = 210; b = 190; }
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * kSide + x) * 4;
        px[0] = static_cast<std::uint8_t>(r); px[1] = static_cast<std::uint8_t>(g); px[2] = static_cast<std::uint8_t>(b); px[3] = 255;
    }
    return img;
}

namespace {

// The ground of the stochastic sampling tests: a 100 m plane, a 2 m repeat of the hashed ground, the sun at -50 and 30 degrees, no
// shadows; the camera 40 m back at `height`, pitched -25 degrees below 40 m and -60 above (manual 15, "Stochastic sampling")
core::BenchOutcome run_stochastic_bench(core::BenchSession& session, const void*, std::string& error) {
    std::int64_t height = 0;
    if (!session.integer("height", 2, 500, height, error)) return core::BenchOutcome::BadInput;
    const std::string_view on = session.text("stochastic");
    if (on != "on" && on != "off") { error = "stochastic: on or off"; return core::BenchOutcome::BadInput; }
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<rhi::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    renderer.bind_mesh(1, renderer.meshes().add_primitive("bench/stochastic-ground", make_plane(100.0f, 4)));
    MaterialAsset ground;
    ground.shader = "Lit";
    ground.surface.smoothness = 0.2f;
    ground.surface.base_map_st = {12.5f, 12.5f, 0, 0};
    ground.surface.stochastic.enabled = on == "on";
    ground.textures["_BaseMap"] = "bench/stochastic-ground";
    const MaterialTextureLoader load = [](const std::string& reference, assets::Image& out) {
        if (reference != "bench/stochastic-ground") return false;
        out = stochastic_ground_texture();
        return true;
    };
    std::vector<std::string> issues;
    const std::uint32_t material = add_material_asset(renderer.materials(), renderer.textures(), "bench/stochastic-ground", ground, load, issues);
    if (!issues.empty()) { error = issues.front(); return core::BenchOutcome::Failed; }
    renderer.bind_material(2, material);
    ecs::World world;
    const ecs::Entity camera = world.create<scene::Transform, Camera>();
    world.get<Camera>(camera)->clear_color = {0.55f, 0.70f, 0.95f, 1.0f};
    world.get<scene::Transform>(camera)->position = {0, static_cast<float>(height), 40.0f};
    world.get<scene::Transform>(camera)->rotation = quat_from_euler_degrees(height < 40 ? -25.0f : -60.0f, 0, 0);
    const ecs::Entity light = world.create<scene::Transform, Light>();
    world.get<scene::Transform>(light)->rotation = quat_from_euler_degrees(-50, 30, 0);
    world.get<Light>(light)->kind = LightKind::Directional;
    set_reference_intensity(*world.get<Light>(light), 1.5f);
    const ecs::Entity floor = world.create<scene::Transform, MeshRenderer>();
    world.get<MeshRenderer>(floor)->mesh.id = 1;
    world.get<MeshRenderer>(floor)->material.id = 2;
    world.advance_tick();
    RenderSettings settings = test_scene_settings();
    settings.metal_quad_guard = false;
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    settings.shadows = false;
    session.fact("stochastic", core::json::Value(std::string(on)));
    return run_bench_frames(session, *dev, renderer, world, settings, {}, error);
}

constexpr core::BenchParameter kStochasticBenchParams[] = {
    {"stochastic", "on", "on: the ground's base map through the Voronoi cells; off: plain tiling"},
    {"height", "15", "the camera's height in metres, 2 to 500 (pitched -25 degrees below 40 m, -60 above)"},
};

}  // namespace

}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/stochastic-ground",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "stochastic sampling's cost: a 2 m repeat of a hashed ground on 100 m of Lit plane, the cells on or off",
    .steps = 240,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = {},
    .parameters = jage::renderer::kStochasticBenchParams,
    .run = &jage::renderer::run_stochastic_bench,
});
