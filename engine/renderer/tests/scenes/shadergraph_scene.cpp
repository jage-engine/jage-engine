// source: own, manual 21 "The shader graph scenes"

// The shader graph probe: the fog ceiling's grid.
#include <algorithm>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/tools.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
using core::json::Value;

std::string shadergraph_fog_max_reference_name(rhi::Backend backend) {
    return "shadergraph-fog-max" + std::string(rhi::reference_suffix(backend)) + ".rgba";
}
std::string shadergraph_fog_max_reference_path(rhi::Backend backend) {
    const std::string p = test_scene_reference_path();
    return platform::join(std::string(platform::parent_path(p)), shadergraph_fog_max_reference_name(backend));
}

bool render_shadergraph_fog_max_grid(Renderer& renderer, std::vector<std::uint8_t>& out_rgba, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    namespace sg = shadergraph;
    using core::json::Array;
    using core::json::Object;

    auto arr = [](std::initializer_list<float> vals) {
        Array a;
        for (const float f : vals) a.push_back(sg::float_value(f));
        return Value(std::move(a));
    };
    auto block_of = [&](sg::Graph& g, std::string_view desc, std::string& out_id) -> bool {
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == desc) { out_id = b; return true; }
        return sg::add_block(g, desc, out_id, error);
    };

    sg::Graph g = sg::new_graph("fog-max-grid", sg::TargetMaterial::Lit);
    std::string b_base, b_met, b_sm, b_occ;
    if (!sg::set_target(g, "render_face", Value("both"), error) ||
        !block_of(g, "SurfaceDescription.BaseColor", b_base) ||
        !block_of(g, "SurfaceDescription.Metallic", b_met) ||
        !block_of(g, "SurfaceDescription.Smoothness", b_sm) ||
        !block_of(g, "SurfaceDescription.Occlusion", b_occ) ||
        !sg::set_input(g, b_base, 0, arr({0.9f, 0.25f, 0.1f}), error) ||
        !sg::set_input(g, b_met, 0, arr({0.0f}), error) ||
        !sg::set_input(g, b_sm, 0, arr({0.2f}), error) ||
        !sg::set_input(g, b_occ, 0, arr({0.0f}), error)) {
        return false;
    }

    auto make_mat = [&](const char* key, double fog_max) -> std::uint32_t {
        Value m = sg::default_material(g, key, key);
        m.find("properties")->set("fog_max", Value(fog_max));
        std::vector<std::string> issues;
        const MaterialTextureLoader none;
        const std::uint32_t idx = add_graph_material(renderer.materials(), renderer.textures(), key, g, key, m, none, sg::GenerateOptions{}, issues);
        if (!issues.empty() && error.empty()) error = issues.front();
        return issues.empty() ? idx : 0u;
    };

    const std::uint32_t mat_full = make_mat("sgr-grid/fog-max-100", 1.0);
    const std::uint32_t mat_cap = make_mat("sgr-grid/fog-max-085", 0.85);
    if (mat_full == 0u || mat_cap == 0u) return false;

    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const ParticleQuad pq = make_particle_quad({0, 0, 0}, 1, 1, full, full, 0, white);
    const std::uint32_t quad_mesh = renderer.meshes().add_vertices("sgr-grid/quad", pq.vertices, pq.indices);
    if (quad_mesh == 0u) { error = "fog-max grid quad mesh failed"; return false; }

    constexpr std::uint32_t kCell = 64, kGrid = 128;
    out_rgba.assign(static_cast<std::size_t>(kGrid) * kGrid * 4u, 0u);

    constexpr std::uint64_t kMeshId = 981001, kMatFullId = 981002, kMatCapId = 981003;
    renderer.bind_mesh(kMeshId, quad_mesh);
    renderer.bind_material(kMatFullId, mat_full);
    renderer.bind_material(kMatCapId, mat_cap);

    ecs::World world;
    auto spawn_quad = [&](float cx, std::uint64_t mat_id) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = {cx, 0.0f, -55.0f};
        t->scale = {80.0f, 120.0f, 1.0f};
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = kMeshId;
        mr->material.id = mat_id;
    };
    spawn_quad(-40.0f, kMatFullId);
    spawn_quad(40.0f, kMatCapId);

    const ecs::Entity cam_ent = world.create<scene::Transform, Camera>();
    world.get<scene::Transform>(cam_ent)->position = {0.0f, 0.0f, 5.0f};
    Camera* cam = world.get<Camera>(cam_ent);
    cam->fov = 60.0f; cam->msaa = 1; cam->ev100 = 15.0f;
    cam->clear_flags = CameraClearFlags::SolidColor;
    cam->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};

    const ecs::Entity sun_ent = world.create<scene::Transform, Light>();
    Light* sun = world.get<Light>(sun_ent);
    sun->kind = LightKind::Directional;
    set_reference_intensity(*sun, 1.5f);
    sun->shadows = false;
    sun->color = {1.0f, 1.0f, 1.0f, 1.0f};

    const ecs::Entity env_ent = world.create<Environment>();
    Environment* env = world.get<Environment>(env_ent);
    env->ambient_mode = AmbientMode::Flat;
    env->ambient_intensity = 0.0f;
    env->fog = true;
    env->fog_color = {0.1f, 0.4f, 0.9f, 1.0f};
    env->fog_start = 0.0f;
    env->fog_end = 10.0f;
    env->fog_density = 0.5f;

    RenderSettings rs;
    rs.width = rs.height = kCell;
    rs.msaa = 1;
    rs.shadows = false;
    rs.post = false;

    for (std::uint32_t q = 0; q < 4u; ++q) {
        env->fog_mode = q == 0u ? FogMode::Linear : q == 1u ? FogMode::Exponential : FogMode::ExponentialSquared;
        if (q == 3u) {
            FrameOverride ov;
            ov.active = true;
            ov.fog = true;
            ov.fog_medium = true;
            ov.fog_color[0] = 0.1f; ov.fog_color[1] = 0.4f; ov.fog_color[2] = 0.9f;
            ov.fog_air[3] = 0.5f;
            ov.fog_zone_count = 1;
            ov.fog_zone_base = 0.0f;
            ov.fog_zones[0].centre[2] = -25.0f;
            ov.fog_zones[0].axis_x[3] = 200.0f;
            ov.fog_zones[0].axis_z[3] = 20.0f;
            ov.fog_zones[0].extent[0] = 200.0f; ov.fog_zones[0].extent[1] = 2.0f;
            ov.fog_zones[0].values[0] = 0.5f;
            ov.exposure_ev100 = 15.0f;
            renderer.set_frame_override(ov);
        } else {
            renderer.set_frame_override({});
        }
        world.advance_tick();
        std::vector<std::uint8_t> cell;
        if (!renderer.render_to_image(world, rs, cell, error)) {
            renderer.set_frame_override({});
            return false;
        }
        const std::uint32_t ox = (q & 1u) * kCell;
        const std::uint32_t oy = (q >> 1u) * kCell;
        for (std::uint32_t y = 0; y < kCell; ++y) {
            const std::size_t src = static_cast<std::size_t>(y) * kCell * 4u;
            const std::size_t dst = (static_cast<std::size_t>(oy + y) * kGrid + ox) * 4u;
            std::memcpy(out_rgba.data() + dst, cell.data() + src, kCell * 4u);
        }
    }
    renderer.set_frame_override({});
    return true;
}

namespace {
bool probe_shadergraph_fog_max() {
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return false;
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return false;
    std::vector<std::uint8_t> first, second, ref;
    if (!render_shadergraph_fog_max_grid(renderer, first, error) || !render_shadergraph_fog_max_grid(renderer, second, error)) {
        core::emit(core::Severity::Error, "renderer", "shadergraph-fog-max: " + error);
        return false;
    }
    const std::string ref_path = shadergraph_fog_max_reference_path(dev->capabilities().backend);
    if (!platform::read_file(ref_path, ref)) {
        core::emit(core::Severity::Error, "renderer", "shadergraph-fog-max: missing reference " + ref_path);
        return false;
    }
    return first == second && rhi::compare_reference(first, ref, 1) == 0;
}
}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("shadergraph-fog-max", "renderer", &jage::renderer::probe_shadergraph_fog_max);
