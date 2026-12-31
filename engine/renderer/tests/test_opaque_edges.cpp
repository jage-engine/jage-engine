// The white wall gives the share of each pixel that a leaning black post leaves free.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace rn = jage::renderer;
namespace sg = jage::shadergraph;
using jage::scene::Transform;
using jage::ecs::Entity;
using Image = std::vector<float>;
constexpr std::uint32_t kWidth = 160, kHeight = 100;

struct EdgeScene {
    rn::Renderer& renderer;
    jage::ecs::World world;
    rn::RenderSettings settings;
    Entity post{}, wall{};
    std::uint64_t id = 100;
    std::vector<std::string> issues;

    explicit EdgeScene(rn::Renderer& r) : renderer(r) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        const auto camera = world.create<Transform, rn::Camera>();
        world.get<Transform>(camera)->position.z = 5;
        world.get<rn::Camera>(camera)->clear_flags = rn::CameraClearFlags::SolidColor;
        const float uv[] = {0, 0, 1, 1}, white[] = {1, 1, 1, 1};
        const auto q = rn::make_particle_quad({}, 1, 1, uv, uv, 0, white);
        renderer.bind_mesh(1, renderer.meshes().add_vertices("edge/quad", q.vertices, q.indices));
        rn::MaterialAsset plain;
        plain.shader = "Unlit";
        plain.surface.base_color = {1, 1, 1, 1};
        wall = quad(-3, 24, 24, material("edge/wall", plain));
        plain.surface.base_color = {0, 0, 0, 1};
        post = quad(2, 0.6f, 6, material("edge/post", plain));
        world.get<Transform>(post)->rotation = rn::quat_from_euler_degrees(0, 0, 13);
        settings.width = kWidth;
        settings.height = kHeight;
        settings.shadows = false;
    }

    std::uint32_t material(const char* key, const rn::MaterialAsset& m) {
        return rn::add_material_asset(renderer.materials(), renderer.textures(), key, m, {}, issues);
    }

    Entity quad(float z, float width, float height, std::uint32_t m) {
        const auto e = world.create<Transform, rn::MeshRenderer>();
        world.get<Transform>(e)->position.z = z;
        world.get<Transform>(e)->scale = {width, height, 1};
        auto* mesh = world.get<rn::MeshRenderer>(e);
        mesh->mesh.id = 1;
        mesh->material.id = ++id;
        renderer.bind_material(id, m);
        return e;
    }

    bool draw(Image& image) {
        std::string error;
        world.advance_tick();
        if (!renderer.render_to_float(world, settings, image, error)) {
            std::printf("edge: %s\n", error.c_str());
            return false;
        }
        return image.size() == std::size_t{settings.width} * settings.height * 4;
    }
};

std::uint32_t depth_graph(EdgeScene& scene) {
    using namespace jage::core::json;
    sg::Graph g = sg::new_graph("edge", sg::TargetMaterial::Unlit);
    std::string error, depth, gap, fade, alpha;
    JAGE_CHECK(sg::set_target(g, "surface", Value("transparent"), error));
    const auto grey = sg::float_value(jage::assets::linear_to_srgb(0.125f));
    JAGE_CHECK(sg::set_input(g, g.fragment_blocks.front(), 0, Value(Array{grey, grey, grey}), error));
    JAGE_CHECK(sg::add_node(g, "SceneDepth", 0, 0, Value(Object{{"mode", Value("eye")}}), depth, error));
    JAGE_CHECK(sg::add_node(g, "Subtract", 0, 0, Value(Object{}), gap, error));
    JAGE_CHECK(sg::connect(g, depth, 1, gap, 0, error));
    JAGE_CHECK(sg::set_input(g, gap, 1, sg::float_value(5), error));  // the card's eye depth
    JAGE_CHECK(sg::add_node(g, "Saturate", 0, 0, Value(Object{}), fade, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(g, gap, 2, fade, 0, error));
    JAGE_CHECK(sg::connect(g, fade, 1, alpha, 0, error));
    const auto m = sg::default_material(g, "edge/graph", "edge/graph");
    return rn::add_graph_material(scene.renderer.materials(), scene.renderer.textures(), "edge/graph", g, "edge/graph", m, {}, sg::GenerateOptions{}, scene.issues);
}

std::uint32_t soft_particle(EdgeScene& scene) {
    rn::MaterialAsset m;
    m.shader = "ParticlesUnlit";
    m.particle.surface = rn::SurfaceType::Transparent;
    m.particle.preserve_specular = false;
    m.particle.base_color = {0.125f, 0.125f, 0.125f, 1};
    m.particle.soft_particles = true;
    m.particle.soft_particles_far = 1;
    return scene.material("edge/particle", m);
}

void check_share(const char* label, const Image& wall, const Image& picture, std::size_t channel, std::uint32_t samples) {
    const float full = picture[channel];
    std::size_t mixed = 0, missing = 0, excess = 0;
    for (std::size_t i = 0; i < wall.size(); i += 4) {
        if (wall[i] > 0.01f && wall[i] < 0.99f) ++mixed;
        const float delta = picture[i + channel] - wall[i] * full;
        if (delta < -0.002f) ++missing;
        if (!(delta <= 0.002f)) ++excess;
    }
    std::printf("%s %ux channel %zu: full %.4f, mixed %zu, missing %zu, excess %zu, image %016llx\n", label, samples, channel,
                static_cast<double>(full), mixed, missing, excess, static_cast<unsigned long long>(jage::core::xxh64(picture.data(), picture.size() * sizeof(float))));
    JAGE_CHECK(full > 0.05f && wall[0] > 0.99f && wall[(kHeight / 2 * kWidth + kWidth / 2) * 4] < 0.01f);
    JAGE_CHECK(samples == 1 ? mixed == 0 : mixed > 100);
    JAGE_CHECK(missing == 0 && excess == 0);
}

template<class Test>
void at_edge(Test test) {
    auto device = jage::test::try_create_native_device("opaque-edge", true);
    if (!jage::test::require_graphics_device(device, "opaque edges")) return;
    if (!rn::msaa_depth_resolve_capable(device->capabilities()) || jage::rhi::supported_samples(device->capabilities(), 4) != 4) {
        std::printf("    no four-sample linear depth resolve\n");
        return;
    }
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*device);
    std::string error;
    if (!renderer->init(error)) { std::printf("%s\n", error.c_str()); JAGE_CHECK(false); return; }
    EdgeScene scene(*renderer);
    test(scene);
    JAGE_CHECK(scene.issues.empty());
}

void fade_at_edge(EdgeScene& scene, bool graph) {
    const char* label = graph ? "Scene Depth" : "soft particle";
    const Entity layer = scene.quad(0, 16, 16, graph ? depth_graph(scene) : soft_particle(scene));
    scene.settings.requires_depth_texture = true;
    Image wall, picture;
    for (const auto samples : {1u, 4u}) {
        scene.settings.msaa = samples;
        scene.world.set_enabled(layer, false);
        if (!scene.draw(wall)) { JAGE_CHECK(false); return; }
        scene.world.set_enabled(layer, true);
        if (!scene.draw(picture)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(scene.renderer.stats().depth_texture && std::abs(picture[0] - 0.125f) < 0.002f);
        check_share(label, wall, picture, 0, samples);
    }
    if (!rn::temporal_capable(scene.renderer.device().capabilities())) return;
    scene.settings.aa_method = rn::AaMethod::Temporal;
    scene.renderer.reset_history();
    for (int i = 0; i < 8; ++i) if (!scene.draw(picture)) { JAGE_CHECK(false); return; }
    const auto& stats = scene.renderer.stats();
    JAGE_CHECK(stats.aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal) && stats.history_valid);
    float brightest = 0;
    for (std::size_t i = 0; i < picture.size(); i += 4) brightest = std::max(brightest, picture[i]);
    std::printf("%s temporal: brightest %.4f, image %016llx\n", label, static_cast<double>(brightest),
                static_cast<unsigned long long>(jage::core::xxh64(picture.data(), picture.size() * sizeof(float))));
    JAGE_CHECK(std::abs(brightest - 0.125f) < 0.002f);
}
}  // namespace

JAGE_TEST(urpshadersgpu, soft_particles_cover_the_free_samples_of_an_opaque_edge) {
    at_edge([](EdgeScene& scene) { fade_at_edge(scene, false); });
}

JAGE_TEST(shadergraphrender, scene_depth_fades_cover_the_free_samples_of_an_opaque_edge) {
    at_edge([](EdgeScene& scene) { fade_at_edge(scene, true); });
}
