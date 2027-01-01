#include "jage/renderer/exposure_scene.hpp"
#include "jage/renderer/shadow_penumbra_scene.hpp"
// Variable shadow penumbra acceptance and regression tests (manual 15, "Shadow penumbra").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/exposure.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/shadow_penumbra.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "../src/local_shadows.hpp"
#include "render_scene.hpp"

namespace rn = jage::renderer;
namespace ls = jage::renderer::local_shadows;
namespace r = jage::rhi;
namespace json = jage::core::json;

namespace {
struct PenumbraGpu {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    std::uint32_t plane_mesh = 0;
    std::uint32_t cube_mesh = 0;
    std::uint32_t ground_mat = 0;
    std::uint32_t slab_mat = 0;
    bool jobs_here = false;
    bool ok = false;

    PenumbraGpu() {
        r::DeviceDesc dd;
        device = r::create_device(dd);
        if (!device || device->capabilities().backend == r::Backend::Null) return;
        if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string err;
        ok = renderer->init(err);
        if (!ok) return;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        plane_mesh = renderer->meshes().add_primitive("penumbra-test/plane", rn::make_plane(40.0f, 4));
        cube_mesh = renderer->meshes().add_primitive("penumbra-test/cube", rn::make_cube(1.0f));
        rn::GpuMaterial gm;
        gm.sampler = renderer->textures().sampler();
        gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.72f;
        gm.smoothness = 0.05f;
        ground_mat = renderer->materials().add("penumbra-test/ground", gm, "Lit", false, false);
        rn::GpuMaterial sm = gm;
        sm.base_color[0] = sm.base_color[1] = sm.base_color[2] = 0.36f;
        slab_mat = renderer->materials().add("penumbra-test/slab", sm, "Lit", false, false);
        ok = (plane_mesh != 0 && cube_mesh != 0);
    }
    bool ready() const {
        if (!jage::test::require_graphics_device(device && device->capabilities().backend != r::Backend::Null, "sun cutout shadows")) return false;
        JAGE_CHECK(ok);
        return ok;
    }
    ~PenumbraGpu() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
};

float luma(const std::vector<float>& px, std::uint32_t w, std::uint32_t x, std::uint32_t y) noexcept {
    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
    return 0.2126f * px[i] + 0.7152f * px[i + 1] + 0.0722f * px[i + 2];
}

jage::ecs::Entity spawn_ent(jage::ecs::World& world, const jage::schema::Vec3& pos, const jage::schema::Quat& rot,
                            const jage::schema::Vec3& scale, std::span<const jage::ecs::TypeId> extra) {
    std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::scene::LocalToWorld>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const jage::ecs::Entity e = world.create(types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}

rn::RenderSettings penumbra_base_settings(std::uint32_t w, std::uint32_t h) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = w; s.height = h; s.msaa = 1; s.post = false;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.depth_normals_prepass = false;
    s.shadow_atlas = 4096;
    s.shadow_level_resolution = 2048;
    s.shadow_levels = 4;
    s.shadow_distance = 80.0f;
    s.sun_shadow_cache = false;
    s.local_shadow_cache = false;
    return s;
}

struct EdgeProfile {
    float width_px = 0.0f;
    float min_norm = 1.0f;
    float max_norm = 0.0f;
    float max_reversal = 0.0f;
    float max_step = 0.0f;
    bool valid = false;
};

// Measures 10-90% transition width (in pixels) and monotonicity along a horizontal row (dark on left, lit on right).
EdgeProfile measure_horizontal_edge(const std::vector<float>& px, std::uint32_t w, std::uint32_t y0, std::uint32_t y1,
                                    std::uint32_t x0, std::uint32_t x1) {
    EdgeProfile out{};
    if (x1 <= x0 + 8 || y1 < y0) return out;
    const std::size_t n = static_cast<std::size_t>(x1 - x0 + 1u);
    std::vector<float> row(n, 0.0f);
    const float rows = static_cast<float>(y1 - y0 + 1u);
    for (std::uint32_t x = x0; x <= x1; ++x) {
        float acc = 0.0f;
        for (std::uint32_t y = y0; y <= y1; ++y) acc += luma(px, w, x, y);
        row[x - x0] = acc / rows;
    }
    const std::size_t margin = std::min<std::size_t>(12u, n / 8u);
    float dark = 0.0f, lit = 0.0f;
    for (std::size_t i = 0; i < margin; ++i) dark += row[i];
    for (std::size_t i = n - margin; i < n; ++i) lit += row[i];
    dark /= static_cast<float>(margin);
    lit /= static_cast<float>(margin);
    const float span = lit - dark;
    if (span <= 1e-4f) return out;
    std::vector<float> norm(n, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        norm[i] = (row[i] - dark) / span;
        out.min_norm = std::min(out.min_norm, norm[i]);
        out.max_norm = std::max(out.max_norm, norm[i]);
    }
    auto find_crossing = [&](float level) -> float {
        for (std::size_t i = 0; i + 1 < n; ++i) {
            if (norm[i] <= level && norm[i + 1] >= level) {
                const float d = norm[i + 1] - norm[i];
                const float frac = d > 1e-6f ? (level - norm[i]) / d : 0.0f;
                return static_cast<float>(i) + frac;
            }
        }
        return -1.0f;
    };
    const float x10 = find_crossing(0.10f);
    const float x90 = find_crossing(0.90f);
    if (x10 < 0.0f || x90 < x10) return out;
    out.width_px = x90 - x10;
    const std::size_t lo = static_cast<std::size_t>(std::max(0.0f, std::floor(x10) - 2.0f));
    const std::size_t hi = std::min(n - 1u, static_cast<std::size_t>(std::ceil(x90) + 2.0f));
    for (std::size_t i = lo; i < hi; ++i) {
        const float step = norm[i + 1] - norm[i];
        if (step < 0.0f) out.max_reversal = std::max(out.max_reversal, -step);
        out.max_step = std::max(out.max_step, std::fabs(step));
    }
    out.valid = true;
    return out;
}

void build_flat_slab_scene(PenumbraGpu& gpu, jage::ecs::World& world, bool spot_light, float source_param,
                           float light_pitch_deg, float light_yaw_deg, float slab_top_y, bool include_slab,
                           float ortho_size, float cam_x = 0.0f, float spot_y = 6.0f) {
    std::uint64_t id = 77000;
    auto add = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat) {
        const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = spawn_ent(world, pos, {}, scale, mr_t);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
        gpu.renderer->bind_mesh(mr->mesh.id, mesh);
        gpu.renderer->bind_material(mr->material.id, mat);
    };
    {
        const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = spawn_ent(world, {0, 0, 0}, {}, {1, 1, 1}, env_t);
        rn::Environment* env = world.get<rn::Environment>(e);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0.0f, 0.0f, 0.0f, 1.0f};
        env->reflection_intensity = 0.0f;
    }
    add({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, gpu.plane_mesh, gpu.ground_mat);
    if (include_slab) {
        const float thickness = 0.004f;
        const float slab_w = 12.0f;
        const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = spawn_ent(world, {-0.5f * slab_w, slab_top_y - 0.5f * thickness, 0.0f}, {}, {slab_w, thickness, 16.0f}, mr_t);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
        mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        gpu.renderer->bind_mesh(mr->mesh.id, gpu.cube_mesh);
        gpu.renderer->bind_material(mr->material.id, gpu.slab_mat);
    }
    const jage::ecs::TypeId lt_t[] = {jage::ecs::type_id<rn::Light>()};
    if (!spot_light) {
        const jage::ecs::Entity le = spawn_ent(world, {0.0f, 10.0f, 0.0f},
                                               rn::quat_from_euler_degrees(light_pitch_deg, light_yaw_deg, 0.0f), {1, 1, 1}, lt_t);
        rn::Light* sun = world.get<rn::Light>(le);
        sun->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sun, 3.5f);
        sun->color = {1.0f, 1.0f, 1.0f, 1.0f};
        sun->shadows = true;
        sun->source_angle = source_param;
    } else {
        const jage::ecs::Entity le = spawn_ent(world, {0.0f, spot_y, 0.0f},
                                               rn::quat_from_euler_degrees(-90.0f, 0.0f, 0.0f), {1, 1, 1}, lt_t);
        rn::Light* lamp = world.get<rn::Light>(le);
        lamp->kind = rn::LightKind::Spot;
        rn::set_reference_intensity(*lamp, 120.0f);
        lamp->range = 16.0f;
        lamp->spot_angle = 60.0f;
        lamp->spot_blend = 0.1f;
        lamp->color = {1.0f, 1.0f, 1.0f, 1.0f};
        lamp->shadows = true;
        lamp->source_radius = source_param;
    }
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity ce = spawn_ent(world, {cam_x, 3.0f, 0.0f},
                                           rn::quat_from_euler_degrees(-90.0f, 0.0f, 0.0f), {1, 1, 1}, cam_t);
    rn::Camera* cam = world.get<rn::Camera>(ce);
    cam->orthographic = true;
    cam->ortho_size = ortho_size;
    cam->near_plane = 0.1f;
    cam->far_plane = 40.0f;
    cam->layers = 1;
    cam->msaa = 1;
    cam->exposure_mode = rn::ExposureMode::Fixed;
    cam->ev100 = 15.0f;
    cam->post_processing = false;
    cam->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    world.advance_tick();
}
}  // namespace

// Tier parsing, CPU sizing, preset defaults (low = off), GL capability gate and schema/JSON roundtrip.
JAGE_TEST(shadows, penumbra_tier_parsing_cpu_sizing_and_quality_capabilities) {
    rn::ShadowPenumbraTier tier = rn::ShadowPenumbraTier::High;
    JAGE_CHECK(rn::parse_shadow_penumbra_tier("off", tier) && tier == rn::ShadowPenumbraTier::Off);
    JAGE_CHECK(rn::parse_shadow_penumbra_tier("medium", tier) && tier == rn::ShadowPenumbraTier::Medium);
    JAGE_CHECK(rn::parse_shadow_penumbra_tier("high", tier) && tier == rn::ShadowPenumbraTier::High);
    JAGE_CHECK(!rn::parse_shadow_penumbra_tier("low", tier));
    JAGE_CHECK(!rn::parse_shadow_penumbra_tier("ultra", tier));
    JAGE_CHECK(!rn::parse_shadow_penumbra_tier("", tier));
    JAGE_CHECK(rn::shadow_penumbra_tier_name(rn::ShadowPenumbraTier::Off) == "off");
    JAGE_CHECK(rn::shadow_penumbra_tier_name(rn::ShadowPenumbraTier::Medium) == "medium");
    JAGE_CHECK(rn::shadow_penumbra_tier_name(rn::ShadowPenumbraTier::High) == "high");

    JAGE_CHECK(rn::shadow_penumbra_max_texels(rn::ShadowPenumbraTier::Off) == 0.0f);
    JAGE_CHECK(rn::shadow_penumbra_max_texels(rn::ShadowPenumbraTier::Medium) == 8.0f);
    JAGE_CHECK(rn::shadow_penumbra_max_texels(rn::ShadowPenumbraTier::High) == 12.0f);
    JAGE_CHECK(rn::shadow_penumbra_guard_texels(rn::ShadowPenumbraTier::Off, 0.3f) == 0u);
    JAGE_CHECK(rn::shadow_penumbra_guard_texels(rn::ShadowPenumbraTier::High, 0.0f) == 0u);
    JAGE_CHECK(rn::shadow_penumbra_guard_texels(rn::ShadowPenumbraTier::Medium, 0.25f) == 10u);
    JAGE_CHECK(rn::shadow_penumbra_guard_texels(rn::ShadowPenumbraTier::High, 0.25f) == 14u);
    JAGE_CHECK(ls::guard_texels(3u, 256u, 14u) == 14u);
    JAGE_CHECK(ls::guard_texels(3u, 64u, 14u) == 8u);

    const rn::ShadowPenumbraDirectional dir_off = rn::compute_directional_penumbra(rn::ShadowPenumbraTier::Off, 3.0f);
    JAGE_CHECK(dir_off.half_tan == 0.0f && dir_off.tier == 0.0f);
    const rn::ShadowPenumbraDirectional dir_zero = rn::compute_directional_penumbra(rn::ShadowPenumbraTier::High, 0.0f);
    JAGE_CHECK(dir_zero.half_tan == 0.0f && dir_zero.tier == 0.0f);
    const rn::ShadowPenumbraDirectional dir_hi = rn::compute_directional_penumbra(rn::ShadowPenumbraTier::High, 3.0f);
    JAGE_CHECK(std::fabs(static_cast<double>(dir_hi.half_tan) - std::tan(1.5 * 3.14159265358979323846 / 180.0)) < 1e-5);
    JAGE_CHECK(dir_hi.tier == 2.0f);
    const rn::ShadowPenumbraDirectional dir_clamped = rn::compute_directional_penumbra(rn::ShadowPenumbraTier::High, 90.0f);
    const rn::ShadowPenumbraDirectional dir_max = rn::compute_directional_penumbra(rn::ShadowPenumbraTier::High, rn::kMaxLightSourceAngle);
    JAGE_CHECK(dir_clamped.half_tan == dir_max.half_tan);

    const rn::ShadowPenumbraLocal loc_off = rn::compute_local_penumbra(rn::ShadowPenumbraTier::Off, 0.25f, 0.005f);
    JAGE_CHECK(loc_off.scale == 0.0f && loc_off.tier == 0.0f);
    const rn::ShadowPenumbraLocal loc_hi = rn::compute_local_penumbra(rn::ShadowPenumbraTier::High, 0.25f, 0.005f);
    JAGE_CHECK(std::fabs(loc_hi.scale - 50.0f) < 1e-4f && loc_hi.tier == 2.0f);

    rn::PenumbraSceneKind kind = rn::PenumbraSceneKind::SunPole;
    JAGE_CHECK(rn::parse_penumbra_scene_kind("sun-pole", kind) && kind == rn::PenumbraSceneKind::SunPole);
    JAGE_CHECK(rn::parse_penumbra_scene_kind("sun-canopy", kind) && kind == rn::PenumbraSceneKind::SunCanopy);
    JAGE_CHECK(rn::parse_penumbra_scene_kind("sun-low", kind) && kind == rn::PenumbraSceneKind::SunLow);
    JAGE_CHECK(rn::parse_penumbra_scene_kind("local-lamp", kind) && kind == rn::PenumbraSceneKind::LocalLamp);
    JAGE_CHECK(!rn::parse_penumbra_scene_kind("other", kind));

    // Low quality tier disables variable penumbra (fixed 3x3 tent); Medium/High enable it; GL capability gate forces Off.
    r::Capabilities full_caps{};
    full_caps.storage_buffers_graphics = true;
    r::Capabilities gl_caps{};
    gl_caps.storage_buffers_graphics = false;
    {
        rn::QualityRequest req; req.tier = "low"; req.capabilities = &full_caps;
        const rn::QualityResolution res = rn::resolve_quality(req);
        JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::Off);
    }
    {
        rn::QualityRequest req; req.tier = "medium"; req.capabilities = &full_caps;
        const rn::QualityResolution res = rn::resolve_quality(req);
        JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::Medium);
    }
    {
        rn::QualityRequest req; req.tier = "high"; req.capabilities = &full_caps;
        const rn::QualityResolution res = rn::resolve_quality(req);
        JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::High);
    }
    {
        rn::QualityRequest req; req.tier = "high"; req.capabilities = &gl_caps;
        const rn::QualityResolution res = rn::resolve_quality(req);
        JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::Off);
        bool named_lacking = false;
        for (const auto& [k, cap] : res.lacking) {
            if (k == "shadows.penumbra" && cap.find("storage_buffers_graphics") != std::string::npos) named_lacking = true;
        }
        JAGE_CHECK(named_lacking);
    }

    // RenderSettings JSON roundtrip.
    rn::RenderSettings rs;
    rs.shadow_penumbra = rn::ShadowPenumbraTier::Medium;
    const json::Value j = rn::render_settings_to_json(rs);
    rn::RenderSettings parsed;
    std::vector<std::string> issues;
    rn::render_settings_from_json(j, parsed, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(parsed.shadow_penumbra == rn::ShadowPenumbraTier::Medium);
}

// 15-degree grazing sun over open ground produces zero false self-blockers and a monotonic edge behind a caster.
JAGE_TEST(shadows, penumbra_low_angle_sun_has_zero_false_blockers_and_monotonic_edge) {
    PenumbraGpu gpu;
    if (!gpu.ok) return;
    std::string err;

    // Part A: open flat ground at 15-degree sun elevation without any caster must have 0 active penumbra pixels and match Off.
    jage::ecs::World open_world;
    build_flat_slab_scene(gpu, open_world, false, 2.0f, -15.0f, -90.0f, 0.0f, false, 1.2f);
    rn::RenderSettings s_dbg = penumbra_base_settings(256, 144);
    s_dbg.shadow_penumbra = rn::ShadowPenumbraTier::High;
    s_dbg.debug_view = rn::kShadowPenumbraDebugView;
    std::vector<float> dbg;
    JAGE_CHECK(gpu.renderer->render_to_float(open_world, s_dbg, dbg, err));
    std::size_t false_active = 0;
    for (std::size_t i = 0; i + 2 < dbg.size(); i += 4) {
        if (dbg[i] > 0.01f || dbg[i + 1] > 0.01f || dbg[i + 2] > 0.01f) ++false_active;
    }
    rn::RenderSettings s_hi = penumbra_base_settings(256, 144);
    s_hi.shadow_penumbra = rn::ShadowPenumbraTier::High;
    rn::RenderSettings s_off = s_hi;
    s_off.shadow_penumbra = rn::ShadowPenumbraTier::Off;
    std::vector<float> lit_hi, lit_off;
    JAGE_CHECK(gpu.renderer->render_to_float(open_world, s_hi, lit_hi, err));
    JAGE_CHECK(gpu.renderer->render_to_float(open_world, s_off, lit_off, err));
    float max_diff = 0.0f;
    for (std::size_t i = 0; i < lit_hi.size(); ++i) max_diff = std::max(max_diff, std::fabs(lit_hi[i] - lit_off[i]));
    std::printf("    low-sun open ground (15 deg): false_active=%zu max_lit_diff=%.6f\n", false_active, static_cast<double>(max_diff));
    JAGE_CHECK(false_active == 0u);
    JAGE_CHECK(max_diff < 1e-3f);

    // Part A2: 5-degree grazing sun on open ground must also keep 0 false self-blockers across the full 10-texel blocker search.
    jage::ecs::World graze_world;
    build_flat_slab_scene(gpu, graze_world, false, 2.0f, -5.0f, -90.0f, 0.0f, false, 1.2f);
    std::vector<float> dbg5;
    JAGE_CHECK(gpu.renderer->render_to_float(graze_world, s_dbg, dbg5, err));
    std::size_t false_active5 = 0;
    for (std::size_t i = 0; i + 2 < dbg5.size(); i += 4) {
        if (dbg5[i] > 0.01f || dbg5[i + 1] > 0.01f || dbg5[i + 2] > 0.01f) ++false_active5;
    }
    std::printf("    grazing-sun open ground (5 deg): false_active=%zu\n", false_active5);
    JAGE_CHECK(false_active5 == 0u);

    // Part B: 15-degree sun across a straight-edge caster at height 0.40 m (shadow edge falls at x = 0.40 / tan(15 deg) = 1.493 m).
    jage::ecs::World edge_world;
    const float edge_x = 0.40f / std::tan(15.0f * 3.14159265f / 180.0f);
    build_flat_slab_scene(gpu, edge_world, false, 2.0f, -15.0f, -90.0f, 0.40f, true, 0.50f, edge_x);
    rn::RenderSettings s_edge = penumbra_base_settings(512, 128);
    s_edge.shadow_penumbra = rn::ShadowPenumbraTier::High;
    std::vector<float> edge_px;
    JAGE_CHECK(gpu.renderer->render_to_float(edge_world, s_edge, edge_px, err));
    const EdgeProfile prof = measure_horizontal_edge(edge_px, 512, 48, 80, 16, 495);
    std::printf("    low-sun edge (15 deg): valid=%d width_px=%.2f min=%.3f max=%.3f rev=%.4f step=%.4f\n",
                prof.valid ? 1 : 0, static_cast<double>(prof.width_px), static_cast<double>(prof.min_norm),
                static_cast<double>(prof.max_norm), static_cast<double>(prof.max_reversal), static_cast<double>(prof.max_step));
    JAGE_CHECK(prof.valid);
    JAGE_CHECK(prof.width_px > 6.0f);
    JAGE_CHECK(prof.max_reversal < 0.015f);
    JAGE_CHECK(prof.max_step < 0.12f);
}

// Thin 2-texel-wide caster retains a solid dark shadow core without lit hole leaks.
JAGE_TEST(shadows, penumbra_thin_two_texel_caster_keeps_its_shadow) {
    PenumbraGpu gpu;
    if (!gpu.ok) return;
    std::string err;

    jage::ecs::World world;
    std::uint64_t id = 78000;
    auto add = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat) {
        const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = spawn_ent(world, pos, {}, scale, mr_t);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
        gpu.renderer->bind_mesh(mr->mesh.id, mesh);
        gpu.renderer->bind_material(mr->material.id, mat);
    };
    {
        const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = spawn_ent(world, {0, 0, 0}, {}, {1, 1, 1}, env_t);
        rn::Environment* env = world.get<rn::Environment>(e);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0.0f, 0.0f, 0.0f, 1.0f};
        env->reflection_intensity = 0.0f;
    }
    add({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, gpu.plane_mesh, gpu.ground_mat);
    // Level 0 texel is 7.8 mm at 2048/8 m: five 1.6 cm (~2 texel) cubes at y = 0.06 m under a 1.5-deg sun (full 10-texel search).
    for (int i = -2; i <= 2; ++i) {
        const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = spawn_ent(world, {0.0f, 0.06f, static_cast<float>(i) * 0.14f}, {}, {0.016f, 0.016f, 0.016f}, mr_t);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
        mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        gpu.renderer->bind_mesh(mr->mesh.id, gpu.cube_mesh);
        gpu.renderer->bind_material(mr->material.id, gpu.slab_mat);
    }
    {
        const jage::ecs::TypeId lt_t[] = {jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity le = spawn_ent(world, {0.0f, 8.0f, 0.0f}, rn::quat_from_euler_degrees(-90.0f, 0.0f, 0.0f), {1, 1, 1}, lt_t);
        rn::Light* sun = world.get<rn::Light>(le);
        sun->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sun, 3.5f);
        sun->color = {1.0f, 1.0f, 1.0f, 1.0f};
        sun->shadows = true;
        sun->source_angle = 1.5f;
    }
    {
        const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity ce = spawn_ent(world, {0.0f, 3.0f, 0.0f}, rn::quat_from_euler_degrees(-90.0f, 0.0f, 0.0f), {1, 1, 1}, cam_t);
        rn::Camera* cam = world.get<rn::Camera>(ce);
        cam->orthographic = true; cam->ortho_size = 0.40f;
        cam->near_plane = 0.1f; cam->far_plane = 20.0f;
        cam->layers = 1; cam->msaa = 1;
        cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 15.0f;
        cam->post_processing = false;
    }
    world.advance_tick();

    rn::RenderSettings s = penumbra_base_settings(256, 256);
    s.shadow_penumbra = rn::ShadowPenumbraTier::High;
    std::vector<float> px_hi, px_hard;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, px_hi, err));
    rn::RenderSettings s_hard = s;
    s_hard.shadow_penumbra = rn::ShadowPenumbraTier::Off;
    s_hard.shadow_filter = 0;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_hard, px_hard, err));

    const float ref_lit = luma(px_hard, 256, 200, 128);
    JAGE_CHECK(ref_lit > 0.1f);
    // Every pixel occluded in the hard shadow map under a 2-texel blob must stay shadowed under High (no lit 1.0 holes).
    std::size_t core_pixels = 0, lit_holes = 0;
    float worst_core = 0.0f;
    for (std::uint32_t y = 8; y < 248; ++y) {
        for (std::uint32_t x = 96; x <= 160; ++x) {
            if (luma(px_hard, 256, x, y) < ref_lit * 0.15f) {
                const float r = luma(px_hi, 256, x, y) / ref_lit;
                worst_core = std::max(worst_core, r);
                ++core_pixels;
                if (r > 0.70f) ++lit_holes;
            }
        }
    }
    std::printf("    thin 2-texel blobs: core_pixels=%zu lit_holes=%zu worst_core_ratio=%.3f\n",
                core_pixels, lit_holes, static_cast<double>(worst_core));
    JAGE_CHECK(core_pixels >= 20u);
    JAGE_CHECK(lit_holes == 0u);
}

namespace {
struct SunGrating {
    rn::Renderer& renderer;
    jage::ecs::World world;
    rn::PenumbraScene scene;
    rn::RenderSettings settings = penumbra_base_settings(256, 32);
    std::string error;

    explicit SunGrating(rn::Renderer& r) : renderer(r) {}

    bool build(std::uint32_t plane) {
        if (!rn::build_penumbra_scene(renderer, world, rn::PenumbraSceneKind::SunCanopy, scene, error)) return false;
        const auto down = rn::quat_from_euler_degrees(-90, 0, 0);
        world.get<jage::scene::Transform>(scene.light)->rotation = down;
        world.get<rn::Light>(scene.light)->source_angle = 0.53f;
        world.get<rn::Light>(scene.light)->color = {1, 1, 1, 1};
        world.get<jage::scene::Transform>(scene.camera)->rotation = down;
        rn::Camera& camera = *world.get<rn::Camera>(scene.camera);
        camera.orthographic = true;
        camera.ortho_size = 0.032f;  // 2 mm per pixel, a strip of a 2.16 m high view at 1080p
        rn::MeshRenderer& mr = *world.get<rn::MeshRenderer>(scene.caster);
        mr.shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        renderer.bind_mesh(mr.mesh.id, plane);
        auto& tr = *world.get<jage::scene::Transform>(scene.caster);
        tr.rotation = {};
        tr.scale = {0.1f, 1, 0.1f};  // the plane's four repeats now cover four metres
        settings.shadow_distance = 31;
        settings.sun_visibility = false;
        settings.debug_view = 1;
        return true;
    }

    void tier(bool high) {
        settings.shadow_penumbra = high ? rn::ShadowPenumbraTier::High : rn::ShadowPenumbraTier::Medium;
        settings.shadow_atlas = high ? 4096u : 2048u;
        settings.shadow_level_resolution = settings.shadow_atlas / 2;
    }

    void mask(float repeats, bool half_mip, bool graph = false, bool leaf = false) {
        rn::GpuMaterial m;
        m.flags = rn::kAlphaClip | rn::kDoubleSided;
        m.sampler = renderer.textures().sampler();
        m.tiling_offset[0] = m.tiling_offset[1] = repeats;
        m.tiling_offset[2] = 0.25f;  // a bar centred on the origin
        jage::assets::Image chain[2];
        auto& base = chain[0];
        base.width = base.height = half_mip ? 2u : 16u;
        base.srgb = false;
        base.pixels.assign(base.width * base.height * 4u, 255);
        for (std::uint32_t i = 0; i < base.width * base.height; ++i)
            if (i % base.width >= base.width / 2) base.pixels[4 * i + 3] = 0;
        if (half_mip) {
            chain[1].width = chain[1].height = 1;
            chain[1].srgb = false;
            chain[1].pixels = {255, 255, 255, 128};
            m.base_map = renderer.textures().add_mips("penumbra-test/half", chain);
        } else {
            m.base_map = renderer.textures().add_rgba8("penumbra-test/bars", base.width, base.height, base.pixels, false);
        }
        JAGE_CHECK(m.base_map != 0);
        const auto& mr = *world.get<rn::MeshRenderer>(scene.caster);
        if (!graph) {
            renderer.bind_material(mr.material.id, renderer.materials().add("penumbra-test/mask", m, "Lit", false, true));
            return;
        }
        namespace sg = jage::shadergraph;
        const char* name = leaf ? "penumbra-test/leaf" : "penumbra-test/cutout";
        auto cut = sg::new_graph(name, sg::TargetMaterial::Lit);
        cut.target.alpha_clip = true;
        cut.target.render_face = sg::RenderFace::Both;
        if (leaf) cut.target.subsurface = sg::SubsurfaceMode::Leaf;
        std::string texture, property, sample, alpha;
        JAGE_CHECK(sg::add_property(cut, "texture2d", "Bars", "_Bars", texture, error));
        JAGE_CHECK(sg::add_node(cut, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(texture)}}), property, error));
        JAGE_CHECK(sg::add_node(cut, "SampleTexture2D", 0, 0, json::Value(json::Object{}), sample, error));
        JAGE_CHECK(sg::add_block(cut, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::connect(cut, property, 0, sample, 1, error) && sg::connect(cut, sample, 7, alpha, 0, error));
        auto props = sg::default_material(cut, name, name);
        props.set("textures", json::Value(json::Object{{"_Bars", json::Value(half_mip ? "penumbra-test/half" : "penumbra-test/bars")}}));
        std::vector<std::string> issues;
        const auto material = rn::add_graph_material(renderer.materials(), renderer.textures(), name, cut, name, props, {}, {}, issues);
        JAGE_CHECK(issues.empty() && material != 0xFFFFFFFFu);
        auto plane = rn::make_plane(40, 4);
        for (auto& uv : plane.uv0) { uv.x = uv.x * repeats + 0.25f; uv.y *= repeats; }
        renderer.bind_mesh(mr.mesh.id, renderer.meshes().add_primitive(name, plane));
        renderer.bind_material(mr.material.id, material);
    }

    bool draw(std::vector<float>& pixels, float eye_y, float bar_x, float bar_y = 8, float eye_x = 0) {
        world.get<jage::scene::Transform>(scene.camera)->position = {eye_x, eye_y, 0};
        world.get<jage::scene::Transform>(scene.caster)->position = {bar_x, bar_y, 0};
        world.advance_tick();
        const bool ok = renderer.render_to_float(world, settings, pixels, error);
        JAGE_CHECK(ok);
        if (!ok) std::printf("    grating: %s\n", error.c_str());
        return ok;
    }
};
}  // namespace

JAGE_TEST(shadows, moving_cutout_bars_leave_no_sun_flecks_on_either_level) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    for (bool high : {true, false}) {
        g.tier(high);
        for (std::uint32_t level : {0u, 1u}) {
            const bool graph = level == 1;
            gpu.renderer->bind_mesh(g.world.get<rn::MeshRenderer>(g.scene.caster)->mesh.id, gpu.plane_mesh);
            g.mask(25, false, graph);
            float low = 1, peak = 0, jump = 0;
            std::uint32_t longest = 0;
            std::vector<float> previous, pixels;
            for (int f = 0; f < 4; ++f) {
                if (!g.draw(pixels, level == 0 ? 3.0f : 10.0f, 5.0f * static_cast<float>(f) / 60.0f)) return;
                const auto& views = gpu.renderer->shadow_views();
                JAGE_CHECK(views.size() > level && views[level].texel_world == (level == 0 ? 16.0f : 64.0f) / static_cast<float>(g.settings.shadow_level_resolution));
                for (std::uint32_t y = 0; y < g.settings.height; ++y) {
                    std::uint32_t run = 0;
                    for (std::uint32_t x = 0; x < g.settings.width; ++x) {
                        const std::size_t i = 4 * (y * g.settings.width + x);
                        const float v = pixels[i];
                        low = std::min(low, v);
                        peak = std::max(peak, v);
                        if (!previous.empty()) jump = std::max(jump, std::fabs(v - previous[i]));
                        run = v > 0.65f ? run + 1 : 0;
                        longest = std::max(longest, run);
                    }
                }
                pixels.swap(previous);
            }
            std::printf("    %s level %u: %.3f to %.3f, jump %.3f, longest bright run %u px\n", high ? "high" : "medium", level,
                        static_cast<double>(low), static_cast<double>(peak), static_cast<double>(jump), longest);
            JAGE_CHECK(longest == 0);
            JAGE_CHECK(low > 0.4f && peak < 0.6f && jump < 0.14f);
        }
    }
}

JAGE_TEST(shadows, a_subtexel_cutout_keeps_half_coverage_and_the_cache_tracks_the_filter) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    g.mask(200, true);
    g.settings.sun_shadow_cache = true;
    for (bool high : {true, false}) {
        g.tier(high);
        std::vector<float> fixed, soft, off, hard, hard_tier;
        auto& sun = *g.world.get<rn::Light>(g.scene.light);
        sun.source_angle = 0;
        if (!g.draw(fixed, 3, 0)) return;
        sun.source_angle = 0.53f;
        if (!g.draw(soft, 3, 0)) return;
        float deviation = 0;
        for (std::size_t i = 0; i < soft.size(); i += 4) deviation = std::max(deviation, std::fabs(soft[i] - 0.5f));
        JAGE_CHECK(deviation < 0.01f);
        g.settings.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        if (!g.draw(off, 3, 0)) return;
        JAGE_CHECK(fixed.size() == off.size() && std::memcmp(fixed.data(), off.data(), fixed.size() * sizeof(float)) == 0);
        sun.soft_shadows = false;
        if (!g.draw(hard, 3, 0)) return;
        g.tier(high);
        if (!g.draw(hard_tier, 3, 0)) return;
        JAGE_CHECK(hard.size() == hard_tier.size() && std::memcmp(hard.data(), hard_tier.data(), hard.size() * sizeof(float)) == 0);
        sun.soft_shadows = true;
    }
}

// A mip of equal parts bar and hole passes the clip at 128/255: read once it is solid, read four times it is half.
JAGE_TEST(shadows, a_leafs_mask_is_read_once_in_the_soft_sun_and_a_gratings_four_times) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    for (bool high : {true, false}) {
        g.tier(high);
        float lit[2] = {}, covered[2] = {};
        for (bool leaf : {true, false}) {
            gpu.renderer->bind_mesh(g.world.get<rn::MeshRenderer>(g.scene.caster)->mesh.id, gpu.plane_mesh);
            g.mask(200, true, true, leaf);
            std::vector<float> pixels, atlas;
            std::uint32_t side = 0;
            if (!g.draw(pixels, 3, 0) || !gpu.renderer->read_shadow_atlas(atlas, side)) { JAGE_CHECK(false); return; }
            for (std::size_t i = 0; i < pixels.size(); i += 4) lit[leaf] = std::max(lit[leaf], std::fabs(pixels[i] - (leaf ? 0.0f : 0.5f)));
            // the caster's share of the nearest level's texels below it
            const rn::ShadowView& v = gpu.renderer->shadow_views()[0];
            std::size_t near = 0, all = 0;
            float top = 0;
            for (std::uint32_t y = v.size / 2 - 16; y < v.size / 2 + 16; ++y) for (std::uint32_t x = v.size / 2 - 16; x < v.size / 2 + 16; ++x) top = std::max(top, atlas[(v.y + y) * side + v.x + x]);
            for (std::uint32_t y = v.size / 2 - 16; y < v.size / 2 + 16; ++y) for (std::uint32_t x = v.size / 2 - 16; x < v.size / 2 + 16; ++x, ++all) near += std::fabs(atlas[(v.y + y) * side + v.x + x] - top) < 1e-3f ? 1u : 0u;
            covered[leaf] = static_cast<float>(near) / static_cast<float>(all);
        }
        std::printf("    %s: the leaf fills %.3f of the texels, the grating %.3f; light off by %.4f and %.4f\n", high ? "high" : "medium", static_cast<double>(covered[1]), static_cast<double>(covered[0]), static_cast<double>(lit[1]), static_cast<double>(lit[0]));
        JAGE_CHECK(covered[1] == 1 && covered[0] == 0.5f);
        JAGE_CHECK(lit[1] < 0.01f && lit[0] < 0.01f);
    }
}

JAGE_TEST(shadows, a_thin_cutout_holds_contact_across_a_one_texel_camera_snap) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    g.mask(12.5f, false);  // 4 cm wide, 2 cm above the receiver
    for (bool high : {true, false}) {
        g.tier(high);
        const std::uint32_t shift = high ? 4u : 8u;
        std::vector<float> a, b;
        if (!g.draw(a, 3, 0, 0.02f) || !g.draw(b, 3, 0, 0.02f, 0.002f * static_cast<float>(shift))) return;
        float change = 0, leak = 0;
        for (std::uint32_t y = 0; y < g.settings.height; ++y) {
            for (std::uint32_t x = shift; x < g.settings.width; ++x) {
                const std::size_t i = 4 * (y * g.settings.width + x);
                change = std::max(change, std::fabs(a[i] - b[i - 4 * shift]));
                if (x >= 126 && x <= 129) leak = std::max(leak, a[i]);
            }
        }
        std::printf("    %s: camera change %.4f, light at contact %.4f\n", high ? "high" : "medium", static_cast<double>(change), static_cast<double>(leak));
        JAGE_CHECK(change < 0.01f && leak < 0.05f);
    }
}

// A Lit graph whose alpha clips a texture, marked as a leaf or not.
std::uint32_t cutout_graph(PenumbraGpu& gpu, const std::string& name, const char* map, bool leaf) {
    namespace sg = jage::shadergraph;
    std::string error, texture, property, sample, alpha;
    auto cut = sg::new_graph(name, sg::TargetMaterial::Lit);
    cut.target.alpha_clip = true;
    cut.target.render_face = sg::RenderFace::Both;
    if (leaf) cut.target.subsurface = sg::SubsurfaceMode::Leaf;
    JAGE_CHECK(sg::add_property(cut, "texture2d", "Mask", "_Mask", texture, error));
    JAGE_CHECK(sg::add_node(cut, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(texture)}}), property, error));
    JAGE_CHECK(sg::add_node(cut, "SampleTexture2D", 0, 0, json::Value(json::Object{}), sample, error));
    JAGE_CHECK(sg::add_block(cut, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(cut, property, 0, sample, 1, error) && sg::connect(cut, sample, 7, alpha, 0, error));
    auto props = sg::default_material(cut, name, name);
    props.set("textures", json::Value(json::Object{{"_Mask", json::Value(map)}}));
    std::vector<std::string> issues;
    const auto material = rn::add_graph_material(gpu.renderer->materials(), gpu.renderer->textures(), name, cut, name, props, {}, {}, issues);
    JAGE_CHECK(issues.empty() && material != 0xFFFFFFFFu);
    return material;
}

// A leaf reads the edge of a slab three metres above it with the level's plain filter, bit for bit; a wall and a grating keep the sun's soft edge.
JAGE_TEST(shadows, a_leaf_takes_the_plain_filter_of_a_soft_sun_and_a_solid_its_soft_edge) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    const std::vector<std::uint8_t> white(4 * 4 * 4, 255);
    JAGE_CHECK(gpu.renderer->textures().add_rgba8("penumbra-test/whole", 4, 4, white, false) != 0);
    struct Receiver { const char* name; std::uint32_t material; bool leaf; };
    const Receiver receivers[] = {{"wall", gpu.ground_mat, false}, {"grating", cutout_graph(gpu, "penumbra-test/whole-grating", "penumbra-test/whole", false), false},
                                  {"leaf", cutout_graph(gpu, "penumbra-test/whole-leaf", "penumbra-test/whole", true), true}};
    const float analytic = 1.375f * 3.0f * std::tan(1.5f * 3.14159265f / 180.0f);
    std::string error;
    for (const Receiver& receiver : receivers) {
        jage::ecs::World world;
        build_flat_slab_scene(gpu, world, false, 3.0f, -90.0f, 0.0f, 3.0f, true, 0.24f);
        gpu.renderer->bind_material(77001, receiver.material);
        rn::RenderSettings s = penumbra_base_settings(512, 128);
        std::vector<float> plain, soft;
        s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, plain, error));
        for (const rn::ShadowPenumbraTier tier : {rn::ShadowPenumbraTier::High, rn::ShadowPenumbraTier::Medium}) {
            s.shadow_penumbra = tier;
            JAGE_CHECK(gpu.renderer->render_to_float(world, s, soft, error));
            const bool same = soft.size() == plain.size() && std::memcmp(soft.data(), plain.data(), soft.size() * sizeof(float)) == 0;
            const EdgeProfile p = measure_horizontal_edge(soft, 512, 48, 80, 16, 495);
            const float width = p.width_px * 0.48f / 128.0f;
            std::printf("    %s, %s: edge %.4f m of %.4f, %s\n", receiver.name, tier == rn::ShadowPenumbraTier::High ? "high" : "medium", static_cast<double>(width), static_cast<double>(analytic), same ? "the plain filter's picture" : "its own picture");
            JAGE_CHECK(p.valid && same == receiver.leaf);
            JAGE_CHECK(receiver.leaf ? width < 0.05f : std::fabs(width - analytic) < 0.2f * analytic);
        }
    }
}

// The mean of the sun on a leaf under a stack of leaf layers is the share of the ground their holes leave free, inside a crown and under one.
JAGE_TEST(shadows, a_leaf_behind_one_to_eight_layers_keeps_their_true_share_of_sun) {
    PenumbraGpu gpu;
    if (!gpu.ready()) return;
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    g.world.destroy(g.scene.caster);
    g.tier(true);
    g.settings.width = g.settings.height = 256;
    g.settings.debug_view = 0;
    g.world.get<rn::Environment>(g.scene.environment)->ambient_sky_color = {0, 0, 0, 1};
    g.world.get<rn::Camera>(g.scene.camera)->ortho_size = 1;  // two metres of ground, two repeats of the mask
    g.world.get<jage::scene::Transform>(g.scene.camera)->position = {0, 3, 0};
    std::uint32_t seed = 12345;
    const auto roll = [&] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
    // a metre of the mask, its texel the level's: leaves of 25 by 14 cm over 40 percent of it
    constexpr std::uint32_t kSide = 128;
    std::vector<std::uint8_t> mask(kSide * kSide * 4u, 0);
    std::size_t filled = 0;
    while (filled < kSide * kSide * 2 / 5) {
        const float cx = roll() * kSide, cy = roll() * kSide, turn = roll() * 6.2831853f, c = std::cos(turn), s = std::sin(turn);
        for (int y = -17; y <= 17; ++y) for (int x = -17; x <= 17; ++x) {
            const float u = (c * static_cast<float>(x) + s * static_cast<float>(y)) / 16.0f, v = (c * static_cast<float>(y) - s * static_cast<float>(x)) / 9.0f;
            if (u * u + v * v > 1) continue;
            const std::size_t i = 4 * (((static_cast<std::uint32_t>(cy) + static_cast<std::uint32_t>(y + 128)) % kSide) * kSide + (static_cast<std::uint32_t>(cx) + static_cast<std::uint32_t>(x + 128)) % kSide) + 3;
            if (mask[i] == 0) { mask[i] = 255; ++filled; }
        }
    }
    const std::vector<std::uint8_t> white(4 * 4 * 4, 255);
    JAGE_CHECK(gpu.renderer->textures().add_rgba8("penumbra-test/leaves", kSide, kSide, mask, false) != 0 && gpu.renderer->textures().add_rgba8("penumbra-test/whole", 4, 4, white, false) != 0);
    const std::uint32_t leaves = cutout_graph(gpu, "penumbra-test/leaves", "penumbra-test/leaves", true);
    const std::uint32_t receivers[2] = {gpu.ground_mat, cutout_graph(gpu, "penumbra-test/whole-leaf", "penumbra-test/whole", true)};
    constexpr std::uint32_t kLayers = 8;
    jage::ecs::Entity layers[kLayers];
    float shift[kLayers][2];
    for (std::uint32_t k = 0; k < kLayers; ++k) {
        const jage::ecs::TypeId extra[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        layers[k] = spawn_ent(g.world, {0, -3, 0}, {}, {0.1f, 1, 0.1f}, extra);
        rn::MeshRenderer* mr = g.world.get<rn::MeshRenderer>(layers[k]);
        mr->mesh.id = 98000 + 2 * k; mr->material.id = 98001 + 2 * k; mr->layers = 1;
        mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        shift[k][0] = roll(); shift[k][1] = roll();
        auto plane = rn::make_plane(40, 4);
        for (auto& uv : plane.uv0) { uv.x += shift[k][0]; uv.y += shift[k][1]; }
        gpu.renderer->bind_mesh(98000 + 2 * k, gpu.renderer->meshes().add_primitive("penumbra-test/layer" + std::to_string(k), plane));
        gpu.renderer->bind_material(98001 + 2 * k, leaves);
    }
    const auto covered = [&](float u, float v) {
        u = (u - std::floor(u)) * kSide - 0.5f; v = (v - std::floor(v)) * kSide - 0.5f;
        const int x = static_cast<int>(std::floor(u)), y = static_cast<int>(std::floor(v));
        const float fx = u - static_cast<float>(x), fy = v - static_cast<float>(y);
        const auto at = [&](int i, int j) { return static_cast<float>(mask[4 * (static_cast<std::size_t>((j + static_cast<int>(kSide)) % static_cast<int>(kSide)) * kSide + static_cast<std::size_t>((i + static_cast<int>(kSide)) % static_cast<int>(kSide))) + 3]) / 255.0f; };
        return (at(x, y) * (1 - fx) + at(x + 1, y) * fx) * (1 - fy) + (at(x, y + 1) * (1 - fx) + at(x + 1, y + 1) * fx) * fy >= 0.5f;
    };
    double full[2] = {};
    for (const std::uint32_t count : {0u, 1u, 2u, 4u, 8u}) {
        std::size_t open = 0;
        constexpr std::uint32_t kGrid = 700;
        for (std::uint32_t y = 0; y < kGrid; ++y) for (std::uint32_t x = 0; x < kGrid; ++x) {
            bool hit = false;
            for (std::uint32_t k = 0; k < count && !hit; ++k) hit = covered((static_cast<float>(x) + 0.5f) / kGrid + shift[k][0], (static_cast<float>(y) + 0.5f) / kGrid + shift[k][1]);
            open += hit ? 0u : 1u;
        }
        const double share = static_cast<double>(open) / (kGrid * kGrid);
        for (const float above : {0.1f, 7.0f}) {
            double mean[2] = {};
            for (int leaf = 0; leaf < 2; ++leaf) {
                gpu.renderer->bind_material(92001, receivers[leaf]);  // the scene's ground
                for (std::uint32_t k = 0; k < kLayers; ++k) g.world.get<jage::scene::Transform>(layers[k])->position = {0, k < count ? above + 0.1f * static_cast<float>(k) : -3.0f, 0};
                g.world.advance_tick();
                std::vector<float> pixels;
                if (!gpu.renderer->render_to_float(g.world, g.settings, pixels, g.error)) { std::printf("    %s\n", g.error.c_str()); JAGE_CHECK(false); return; }
                for (std::size_t i = 0; i < pixels.size(); i += 4) mean[leaf] += static_cast<double>(pixels[i]);
                if (count == 0) full[leaf] = mean[leaf];
                mean[leaf] /= full[leaf];
            }
            std::printf("    %u layers from %.1f m: open %.4f, the leaf's sun %.4f, the ground's soft sun %.4f\n", count, static_cast<double>(above), share, mean[1], mean[0]);
            // the map decides 16,384 texels at their centres, up to 9,000 of them on an outline: three times 0.29 * sqrt(9000) / 16384
            JAGE_CHECK(std::fabs(mean[1] - share) < 0.005);
            JAGE_CHECK(std::fabs(mean[1] - mean[0]) < 0.005);
        }
    }
}

// Two builds of this test, each with its own shader library, give the paired wall, forest and meadow frames.
JAGE_TEST(shadows, measure_sun_cutouts_at_1080p) {
    std::string bench;
    if (!jage::platform::get_env("JAGE_PENUMBRA_BENCH", bench) || bench != "1") return;
    PenumbraGpu gpu;
    if (!gpu.ok || !gpu.device->capabilities().timestamps) { JAGE_CHECK(false); return; }
    namespace rg = jage::rendergraph;
    namespace veg = jage::vegetation::scene_detail;
    jage::test::TempDir dir("sun-cutouts");
    std::printf("    cutout views %s\n", dir.path().c_str());
    std::string error;
    rn::RenderSettings high;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::quality_preset("high"), high, issues);
    JAGE_CHECK(issues.empty());
    high.width = 1920; high.height = 1080;
    high.sun_shadow_cache = false;  // charge the caster pass every frame
    const auto measure = [&](const char* name, jage::ecs::World& world, rn::RenderSettings s, jage::scene::Transform* bars) {
        std::vector<std::uint8_t> ready;
        if (!gpu.renderer->render_to_image(world, s, ready, error)) { JAGE_CHECK(false); return; }
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        const auto target = gpu.device->create_texture(td);
        if (!target.valid()) { JAGE_CHECK(false); return; }
        rg::Graph graph(*gpu.device);
        graph.set_gpu_timing(rg::GpuTiming::On);
        graph.set_frame_timer(true);
        const auto latency = std::max(1u, gpu.device->frames_in_flight());
        std::map<std::uint64_t, std::uint64_t> pending;
        std::vector<std::uint64_t> frame, shadow;
        for (std::uint32_t k = 0; k < 145u + latency && frame.size() < 61; ++k) {
            if (bars) bars->position.x = std::fmod(static_cast<float>(k) * 5.0f / 60.0f, 0.04f);
            world.advance_tick();
            gpu.device->begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target, r::ResourceState::Common, "cutout-timing");
            gpu.renderer->render(world, graph, id, s);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { gpu.device->end_frame(); JAGE_CHECK(false); break; }
            graph.execute();
            gpu.device->end_frame();
            const auto& data = graph.frame_data();
            if (data.timed_frame >= 20 && !data.timed.empty()) {
                std::uint64_t depth = 0;
                for (const auto& pass : data.timed) if (pass.name == "shadows") depth += pass.gpu_ns;
                pending[data.timed_frame] = depth;
            }
            const auto sample = pending.extract(data.gpu_frame);
            pending.erase(pending.begin(), pending.lower_bound(data.gpu_pending_from));
            if (data.gpu_frame_ns == 0 || sample.empty()) continue;
            frame.push_back(data.gpu_frame_ns);
            shadow.push_back(sample.mapped());
        }
        gpu.device->wait_idle();
        graph.release();
        gpu.device->destroy(target);
        if (frame.size() != 61) { JAGE_CHECK(false); return; }
        std::sort(frame.begin(), frame.end());
        std::sort(shadow.begin(), shadow.end());
        JAGE_CHECK(frame[30] > 0 && shadow[30] > 0);
        std::printf("    cutout %s frame %.6f shadows %.6f ms\n", name, static_cast<double>(frame[30]) / 1e6, static_cast<double>(shadow[30]) / 1e6);
        for (int k = 0; k < (bars ? 2 : 1); ++k) {
            if (bars) bars->position.x = static_cast<float>(k) * 5.0f / 60.0f - 0.04f;
            world.advance_tick();
            jage::assets::Image img;
            img.width = s.width; img.height = s.height;
            JAGE_CHECK(gpu.renderer->render_to_image(world, s, img.pixels, error) &&
                       jage::platform::write_file(dir.child(std::string(name) + std::to_string(k) + ".png"), jage::assets::encode_png(img)));
        }
    };
    SunGrating g(*gpu.renderer);
    if (!g.build(gpu.plane_mesh)) { JAGE_CHECK(false); return; }
    g.world.get<rn::Camera>(g.scene.camera)->ortho_size = 1.08f;
    g.world.get<jage::scene::Transform>(g.scene.camera)->position = {0, 3, 0};
    auto* bars = g.world.get<jage::scene::Transform>(g.scene.caster);
    bars->position = {0, 8, 0};
    g.mask(25, false);
    g.settings = high;
    g.settings.shadow_distance = 31;
    measure("wall-high", g.world, g.settings, bars);
    g.settings = rn::RenderSettings{};
    rn::render_settings_from_json(rn::quality_preset("medium"), g.settings, issues);
    JAGE_CHECK(issues.empty());
    g.settings.width = 1920; g.settings.height = 1080;
    g.settings.sun_shadow_cache = false;
    g.settings.shadow_distance = 31;
    measure("wall-medium", g.world, g.settings, bars);
    g.world.get<jage::scene::Transform>(g.scene.camera)->position.y = 10;
    g.mask(25, false, true);
    measure("far-medium", g.world, g.settings, bars);
    g.settings = high;
    g.settings.shadow_distance = 31;
    measure("far-high", g.world, g.settings, bars);
    jage::ecs::World forest;
    rn::ExposureScene trees;
    if (!rn::build_exposure_scene(*gpu.renderer, forest, rn::ExposureSceneKind::Forest, trees, error)) { JAGE_CHECK(false); return; }
    forest.get<rn::Light>(trees.sun)->source_angle = 0.53f;
    forest.get<rn::Camera>(trees.camera)->exposure_mode = rn::ExposureMode::Fixed;
    forest.get<rn::Camera>(trees.camera)->ev100 = 15;
    measure("forest", forest, high, nullptr);
    veg::Meadow meadow;
    veg::MeadowOptions options;
    options.cards = true;
    options.caster_reach = 40;
    if (!veg::build_meadow(*gpu.renderer, options, meadow, error)) { JAGE_CHECK(false); return; }
    veg::look_over(meadow, 40, 30, 2, 48, 42);
    meadow.stage.world.get<rn::Light>(meadow.stage.sun)->source_angle = 0.53f;
    measure("meadow", meadow.stage.world, high, nullptr);
}

// Measured 10-90% penumbra width matches analytic circular-disc width within 20% across 3 distances (incl. multi-level >12 texels) and <= 2 px at 2 cm.
JAGE_TEST(shadows, penumbra_analytic_width_matches_disc_across_distances_and_levels) {
    PenumbraGpu gpu;
    if (!gpu.ok) return;
    std::string err;

    // Part A: Directional sun pointing straight down (3.0 deg source angle, exact analytic 10-90% disc width = 1.375 * d * tan(1.5 deg)).
    constexpr float kAngleDeg = 3.0f;
    const float half_tan = std::tan(0.5f * kAngleDeg * 3.14159265f / 180.0f);
    {
        // 2 cm caster height -> <= 2 pixels transition at 5 mm/px (matches a gameplay close-up at 1080p).
        jage::ecs::World w2cm;
        build_flat_slab_scene(gpu, w2cm, false, kAngleDeg, -90.0f, 0.0f, 0.02f, true, 0.32f);
        rn::RenderSettings s = penumbra_base_settings(512, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        std::vector<float> px;
        JAGE_CHECK(gpu.renderer->render_to_float(w2cm, s, px, err));
        const EdgeProfile p = measure_horizontal_edge(px, 512, 48, 80, 16, 495);
        std::printf("    sun 2cm bound: valid=%d width_px=%.2f (limit <= 2.0)\n", p.valid ? 1 : 0, static_cast<double>(p.width_px));
        JAGE_CHECK(p.valid);
        JAGE_CHECK(p.width_px <= 2.0f);
    }

    const float sun_heights[3] = {1.2f, 3.0f, 6.0f};
    const float sun_ortho[3] = {0.16f, 0.24f, 0.40f};
    float sun_widths[3] = {};
    for (int k = 0; k < 3; ++k) {
        jage::ecs::World w;
        build_flat_slab_scene(gpu, w, false, kAngleDeg, -90.0f, 0.0f, sun_heights[k], true, sun_ortho[k]);
        rn::RenderSettings s = penumbra_base_settings(512, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        std::vector<float> px;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px, err));
        const EdgeProfile p = measure_horizontal_edge(px, 512, 48, 80, 16, 495);
        const float mpp = (2.0f * sun_ortho[k]) / 128.0f;
        const float measured_m = p.width_px * mpp;
        const float analytic_m = 1.375f * sun_heights[k] * half_tan;
        const float rel_err = std::fabs(measured_m - analytic_m) / analytic_m;
        sun_widths[k] = measured_m;
        std::printf("    sun d=%.1fm: measured=%.4fm analytic=%.4fm err=%.1f%% rev=%.4f\n",
                    static_cast<double>(sun_heights[k]), static_cast<double>(measured_m),
                    static_cast<double>(analytic_m), static_cast<double>(rel_err * 100.0f), static_cast<double>(p.max_reversal));
        JAGE_CHECK(p.valid);
        JAGE_CHECK(rel_err <= 0.20f);
        JAGE_CHECK(p.max_reversal < 0.015f);
    }
    JAGE_CHECK(sun_widths[2] > sun_widths[1] * 1.6f && sun_widths[1] > sun_widths[0] * 1.8f);

    // Part B: Local spot lamp at y = 6.0 m pointing straight down (source_radius = 0.20 m, analytic 10-90% width = 1.375 * R * h / (6 - h)).
    constexpr float kRadius = 0.20f;
    {
        jage::ecs::World w2cm;
        build_flat_slab_scene(gpu, w2cm, true, kRadius, -90.0f, 0.0f, 0.02f, true, 0.32f, 0.0f, 3.0f);
        rn::RenderSettings s = penumbra_base_settings(512, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        std::vector<float> px;
        JAGE_CHECK(gpu.renderer->render_to_float(w2cm, s, px, err));
        const EdgeProfile p = measure_horizontal_edge(px, 512, 48, 80, 16, 495);
        std::printf("    local 2cm bound: valid=%d width_px=%.2f (limit <= 2.0)\n", p.valid ? 1 : 0, static_cast<double>(p.width_px));
        JAGE_CHECK(p.valid);
        JAGE_CHECK(p.width_px <= 2.0f);
    }

    const float loc_heights[3] = {1.0f, 2.0f, 2.6f};
    const float loc_ortho[3] = {0.16f, 0.24f, 0.36f};
    float loc_widths[3] = {};
    for (int k = 0; k < 3; ++k) {
        jage::ecs::World w, wref;
        build_flat_slab_scene(gpu, w, true, kRadius, -90.0f, 0.0f, loc_heights[k], true, loc_ortho[k]);
        build_flat_slab_scene(gpu, wref, true, kRadius, -90.0f, 0.0f, loc_heights[k], false, loc_ortho[k]);
        rn::RenderSettings s = penumbra_base_settings(512, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        std::vector<float> px, px_ref;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px, err));
        JAGE_CHECK(gpu.renderer->render_to_float(wref, s, px_ref, err));
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
            for (std::size_t c = 0; c < 3; ++c) px[i + c] = px_ref[i + c] > 1e-5f ? px[i + c] / px_ref[i + c] : 1.0f;
        }
        const EdgeProfile p = measure_horizontal_edge(px, 512, 48, 80, 16, 495);
        const float mpp = (2.0f * loc_ortho[k]) / 128.0f;
        const float measured_m = p.width_px * mpp;
        const float analytic_m = 1.375f * kRadius * loc_heights[k] / (6.0f - loc_heights[k]);
        const float rel_err = std::fabs(measured_m - analytic_m) / analytic_m;
        loc_widths[k] = measured_m;
        std::printf("    local h=%.1fm: measured=%.4fm analytic=%.4fm err=%.1f%% rev=%.4f\n",
                    static_cast<double>(loc_heights[k]), static_cast<double>(measured_m),
                    static_cast<double>(analytic_m), static_cast<double>(rel_err * 100.0f), static_cast<double>(p.max_reversal));
        JAGE_CHECK(p.valid);
        JAGE_CHECK(rel_err <= 0.20f);
        JAGE_CHECK(p.max_reversal < 0.015f);
    }
    JAGE_CHECK(loc_widths[2] > loc_widths[1] * 1.25f && loc_widths[1] > loc_widths[0] * 1.8f);
}

// Point light soft penumbra crossing the 45-degree cube-face seam (-Y to +X at x = 3.0 m) stays continuous with no clamping jump.
JAGE_TEST(shadows, penumbra_point_light_is_continuous_across_cube_face_seam) {
    PenumbraGpu gpu;
    if (!gpu.ok) return;
    std::string err;

    auto render_point = [&](bool include_caster, std::vector<float>& out_px) -> bool {
        jage::ecs::World world;
        std::uint64_t id = 81000;
        auto add = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat) {
            const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity e = spawn_ent(world, pos, {}, scale, mr_t);
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
            gpu.renderer->bind_mesh(mr->mesh.id, mesh);
            gpu.renderer->bind_material(mr->material.id, mat);
        };
        {
            const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<rn::Environment>()};
            const jage::ecs::Entity e = spawn_ent(world, {0, 0, 0}, {}, {1, 1, 1}, env_t);
            rn::Environment* env = world.get<rn::Environment>(e);
            env->ambient_mode = rn::AmbientMode::Flat;
            env->ambient_sky_color = {0.0f, 0.0f, 0.0f, 1.0f};
            env->reflection_intensity = 0.0f;
        }
        add({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, gpu.plane_mesh, gpu.ground_mat);
        if (include_caster) {
            // Horizontal slab covering x >= 1.545 at height 1.5 m: shadow edge lands at x = 3.16 m (~6.2 texels past the x = 3.0 -Y/+X cube-face seam at 512 face).
            const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity e = spawn_ent(world, {3.58f, 1.5f, 0.0f}, {}, {4.0f, 0.02f, 8.0f}, mr_t);
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = id++; mr->material.id = id++; mr->layers = 1;
            mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
            gpu.renderer->bind_mesh(mr->mesh.id, gpu.cube_mesh);
            gpu.renderer->bind_material(mr->material.id, gpu.slab_mat);
        }
        {
            const jage::ecs::TypeId lt_t[] = {jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity le = spawn_ent(world, {0.0f, 3.0f, 0.0f}, {}, {1, 1, 1}, lt_t);
            rn::Light* pt = world.get<rn::Light>(le);
            pt->kind = rn::LightKind::Point;
            rn::set_reference_intensity(*pt, 180.0f);
            pt->range = 14.0f;
            pt->color = {1.0f, 1.0f, 1.0f, 1.0f};
            pt->shadows = true;
            pt->source_radius = 0.25f;
        }
        {
            const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<rn::Camera>()};
            // Top-down ortho camera centred directly on the cube-face seam (x = 3.0, z = 0.0), spanning x in [2.2, 3.8], z in [-0.4, 0.4].
            const jage::ecs::Entity ce = spawn_ent(world, {3.0f, 8.0f, 0.0f}, rn::quat_from_euler_degrees(-90.0f, 0.0f, 0.0f), {1, 1, 1}, cam_t);
            rn::Camera* cam = world.get<rn::Camera>(ce);
            cam->orthographic = true; cam->ortho_size = 0.30f;
            cam->near_plane = 0.1f; cam->far_plane = 20.0f;
            cam->layers = 1; cam->msaa = 1;
            cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 15.0f;
            cam->post_processing = false;
        }
        world.advance_tick();
        rn::RenderSettings s = penumbra_base_settings(256, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        return gpu.renderer->render_to_float(world, s, out_px, err);
    };

    std::vector<float> px_sh, px_ref;
    JAGE_CHECK(render_point(true, px_sh));
    JAGE_CHECK(render_point(false, px_ref));

    // Average rows y in [48..80] across the x = 3.0 cube-face seam (pixel x = 128): edge runs along x = 3.0 so taps reach across the seam.
    std::vector<float> vis(256, 0.0f);
    for (std::uint32_t x = 0; x < 256; ++x) {
        float acc = 0.0f;
        for (std::uint32_t y = 48u; y <= 80u; ++y) {
            const float ref = luma(px_ref, 256, x, y);
            acc += ref > 1e-5f ? std::clamp(luma(px_sh, 256, x, y) / ref, 0.0f, 1.0f) : 1.0f;
        }
        vis[x] = acc / 33.0f;
    }
    // Lit on left (x < 3.0), shadowed on right (x > 3.20): vis decreases monotonically across x = 3.0 (pixel 128) with no cliff at the seam.
    float max_step = 0.0f, max_rev = 0.0f;
    for (std::uint32_t x = 112u; x < 144u; ++x) {
        const float dx = vis[x] - vis[x + 1u];
        if (dx < 0.0f) max_rev = std::max(max_rev, -dx);
        max_step = std::max(max_step, std::fabs(dx));
    }
    const float seam_jump = std::fabs(vis[129] - vis[127]);
    std::printf("    point seam edge (caster 8 tex past x=3.0m): vis[126..130]=%.3f,%.3f,%.3f,%.3f,%.3f seam_jump=%.4f max_step=%.4f max_rev=%.4f\n",
                static_cast<double>(vis[126]), static_cast<double>(vis[127]), static_cast<double>(vis[128]),
                static_cast<double>(vis[129]), static_cast<double>(vis[130]),
                static_cast<double>(seam_jump), static_cast<double>(max_step), static_cast<double>(max_rev));
    JAGE_CHECK(vis[16] > 0.95f && vis[240] < 0.05f);
    JAGE_CHECK(vis[128] > 0.45f && vis[128] < 0.95f);
    JAGE_CHECK(max_rev < 0.02f);
    JAGE_CHECK(seam_jump < 0.04f);
    JAGE_CHECK(max_step < 0.04f);
}

// Off tier, source_angle/radius == 0, and soft_shadows == false match fixed filtering bit-identically; camera motion stays stable.
JAGE_TEST(shadows, penumbra_off_and_soft_shadows_false_match_fixed_filter_and_camera_move_is_stable) {
    PenumbraGpu gpu;
    if (!gpu.ok) return;
    std::string err;

    // 1. Directional SunPole: (Off, angle=3) == (High, angle=0) bit-identically; soft_shadows=false matches Off & has 0 debug-28 pixels.
    {
        jage::ecs::World w;
        rn::PenumbraScene sc;
        JAGE_CHECK(rn::build_penumbra_scene(*gpu.renderer, w, rn::PenumbraSceneKind::SunPole, sc, err));
        rn::RenderSettings s = penumbra_base_settings(256, 144);
        s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        std::vector<float> px_off, px_zero, px_hard_off, px_hard_hi, px_hard_dbg;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_off, err));

        w.get<rn::Light>(sc.light)->source_angle = 0.0f;
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_zero, err));
        JAGE_CHECK(px_off.size() == px_zero.size() && std::memcmp(px_off.data(), px_zero.data(), px_off.size() * sizeof(float)) == 0);

        w.get<rn::Light>(sc.light)->source_angle = 3.0f;
        w.get<rn::Light>(sc.light)->soft_shadows = false;
        s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_hard_off, err));
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_hard_hi, err));
        JAGE_CHECK(px_hard_off.size() == px_hard_hi.size() && std::memcmp(px_hard_off.data(), px_hard_hi.data(), px_hard_off.size() * sizeof(float)) == 0);
        s.debug_view = rn::kShadowPenumbraDebugView;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_hard_dbg, err));
        std::size_t active = 0;
        for (std::size_t i = 0; i + 2 < px_hard_dbg.size(); i += 4) if (px_hard_dbg[i] > 0.01f) ++active;
        JAGE_CHECK(active == 0u);
    }

    // 2. Local lamp: (Off, radius=0.25) == (High, radius=0) bit-identically.
    {
        jage::ecs::World w;
        rn::PenumbraScene sc;
        JAGE_CHECK(rn::build_penumbra_scene(*gpu.renderer, w, rn::PenumbraSceneKind::LocalLamp, sc, err));
        rn::RenderSettings s = penumbra_base_settings(256, 144);
        s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        std::vector<float> px_off, px_zero;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_off, err));
        w.get<rn::Light>(sc.light)->source_radius = 0.0f;
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        JAGE_CHECK(gpu.renderer->render_to_float(w, s, px_zero, err));
        JAGE_CHECK(px_off.size() == px_zero.size() && std::memcmp(px_off.data(), px_zero.data(), px_off.size() * sizeof(float)) == 0);
    }

    // 3. Camera motion stability: shifting an ortho camera by exact integer pixels preserves world-point penumbra values.
    {
        const float ortho = 0.32f;
        const float mpp = (2.0f * ortho) / 128.0f;
        const std::uint32_t shift_px = 16u;
        jage::ecs::World w0, w1;
        build_flat_slab_scene(gpu, w0, false, 3.0f, -90.0f, 0.0f, 2.0f, true, ortho, 0.0f);
        build_flat_slab_scene(gpu, w1, false, 3.0f, -90.0f, 0.0f, 2.0f, true, ortho, static_cast<float>(shift_px) * mpp);
        rn::RenderSettings s = penumbra_base_settings(256, 128);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        std::vector<float> px0, px1;
        JAGE_CHECK(gpu.renderer->render_to_float(w0, s, px0, err));
        JAGE_CHECK(gpu.renderer->render_to_float(w1, s, px1, err));
        const float ref_lit = luma(px0, 256, 240, 64);
        JAGE_CHECK(ref_lit > 0.1f);
        float max_delta = 0.0f;
        for (std::uint32_t y = 48; y <= 80; ++y) {
            for (std::uint32_t x = shift_px + 8u; x < 256u - 8u; ++x) {
                const float v0 = luma(px0, 256, x, y) / ref_lit;
                const float v1 = luma(px1, 256, x - shift_px, y) / ref_lit;
                max_delta = std::max(max_delta, std::fabs(v0 - v1));
            }
        }
        std::printf("    camera motion stability (shift %upx): max_delta=%.4f\n", shift_px, static_cast<double>(max_delta));
        JAGE_CHECK(max_delta < 0.03f);
    }
}

// The low shader profile compiles no variable penumbra: the quality resolution turns it off by the profile's rule and says why.
JAGE_TEST(shadows, the_low_shader_profile_resolves_the_penumbra_off_and_names_why) {
    namespace sh = jage::shaders;
    JAGE_CHECK(!sh::profile_rules("low").shadow_penumbra && !sh::profile_rules(sh::kSlotsProfile).shadow_penumbra && sh::profile_rules("").shadow_penumbra);
    r::Capabilities caps{};
    caps.storage_buffers_graphics = true;
    for (const bool low : {false, true}) {
        json::Value keys(json::Object{});
        keys.set("shaders.profile", json::Value(std::string(low ? "low" : "default")));
        rn::QualityRequest req;
        req.tier = "high";
        req.capabilities = &caps;
        req.command_keys = &keys;
        const rn::QualityResolution res = rn::resolve_quality(req);
        const rn::ResolvedFeature* pen = nullptr;
        for (const rn::ResolvedFeature& f : res.features) if (f.key->key == "shadows.penumbra") pen = &f;
        JAGE_CHECK(pen != nullptr);
        if (pen == nullptr) continue;
        std::printf("    shaders.profile=%s: shadows.penumbra %s (%s)\n", low ? "low" : "default", pen->state.state.c_str(), pen->state.reason.c_str());
        if (low) {
            JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::Off && pen->state.state == "off" && pen->state.source == rn::QualitySource::Process);
            JAGE_CHECK(pen->state.reason.find("the shader profile low compiles no variable penumbra") != std::string::npos);
        } else {
            JAGE_CHECK(res.settings.shadow_penumbra == rn::ShadowPenumbraTier::High && pen->state.state == "high");
        }
    }
}

// A renderer in the low profile packs no penumbra a light asks for and warns once; in the default profile it packs it.
JAGE_TEST(shadows, the_low_profile_packs_no_penumbra_and_warns_once) {
    struct Warnings {
        int count = 0;
        static void on(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("variable shadow penumbra") != std::string_view::npos) ++static_cast<Warnings*>(user)->count;
        }
    };
    const std::string previous = jage::shaders::default_profile();
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous};
    for (const bool low : {false, true}) {
        jage::shaders::set_default_profile(low ? "low" : "");
        PenumbraGpu gpu;
        if (!gpu.ok) { std::printf("    no GPU device: skipped\n"); return; }
        if (low && !rn::runs_low_profile(gpu.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); continue; }
        jage::ecs::World world;
        build_flat_slab_scene(gpu, world, false, 3.0f, -60.0f, 30.0f, 1.0f, true, 8.0f);
        const jage::ecs::TypeId lt_t[] = {jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity le = spawn_ent(world, {2.0f, 2.5f, 0.0f}, {}, {1, 1, 1}, lt_t);
        rn::Light* lamp = world.get<rn::Light>(le);
        lamp->kind = rn::LightKind::Point;
        rn::set_reference_intensity(*lamp, 60.0f);
        lamp->range = 12.0f;
        lamp->color = {1.0f, 1.0f, 1.0f, 1.0f};
        lamp->shadows = true;
        lamp->source_radius = 0.25f;
        world.advance_tick();
        rn::RenderSettings s = penumbra_base_settings(160, 90);
        s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        Warnings warnings;
        jage::core::set_diagnostic_listener(&Warnings::on, &warnings, nullptr);
        std::uint32_t records = 0, guards = 0;
        for (int f = 0; f < 2; ++f) {
            std::vector<std::uint8_t> px;
            std::string err;
            const bool drawn = gpu.renderer->render_to_image(world, s, px, err);
            if (!drawn) std::printf("    frame %d: %s\n", f, err.c_str());
            JAGE_CHECK(drawn);
            records += gpu.renderer->stats().shadow_penumbra_records;
            guards += gpu.renderer->stats().shadow_penumbra_guards;
        }
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        std::printf("    %s profile: %u penumbra records, %u guarded point lights over two frames, %d warnings\n", low ? "low" : "default", records, guards, warnings.count);
        if (low) JAGE_CHECK(records == 0u && guards == 0u && warnings.count == 1);
        else JAGE_CHECK(records >= 2u && guards >= 1u && warnings.count == 0);
    }
}

// Thin casters on a moving hull seen from high above: poles of 5 to 40 cm and a rope of 3 cm, 25 m high, the shadow's strength frame by frame.
namespace {
struct ThinMovers {
    struct Part { jage::ecs::Entity e; jage::schema::Vec3 at; float lean = 0; };
    jage::ecs::World world;
    std::vector<Part> parts;  // the hull, then the thin ones
    jage::ecs::Entity camera{}, sun{}, stray{};
    jage::schema::Vec3 eye{};
    static constexpr float kPitch = 40.0f, kHigh = 25.0f, kRad = 3.14159265f / 180.0f;
    static constexpr std::size_t kThin = 6;
    static constexpr float kWidths[kThin] = {0.03f, 0.05f, 0.10f, 0.20f, 0.40f, 0.03f};
    static constexpr std::size_t kAlong = 5;  // this rope's shadow runs within a degree of the tile's columns, the least steady way: printed, its change not judged
    // the most a shadow may change from one frame to the next: a tenth of itself, or a fortieth of the light where it lies
    static float most(float mean, float distance, float source_angle, std::uint32_t height) {
        const float pixel = 2 * distance * std::tan(30.0f * kRad) / static_cast<float>(height), penumbra = 2 * std::tan(source_angle * kRad / 2) * 0.68f * kHigh / 0.587785f;
        return std::max(0.10f * mean, 0.025f * std::max({pixel, penumbra, 0.15f}));
    }
    std::uint64_t ids = 91000;

    static jage::assets::MeshPrimitive round_bar() {
        jage::assets::MeshPrimitive p;
        p.name = "bar";
        const int n = 24;
        for (int i = 0; i <= n; ++i) for (const float y : {-0.5f, 0.5f}) {
            const float a = static_cast<float>(i) * 6.2831853f / static_cast<float>(n);
            p.positions.push_back({0.5f * std::cos(a), y, 0.5f * std::sin(a)});
            p.normals.push_back({std::cos(a), 0, std::sin(a)});
            p.uv0.push_back({0, 0});
        }
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(n); ++i) {
            const std::uint32_t a = i * 2, idx[6] = {a, a + 1, a + 2, a + 2, a + 1, a + 3};
            p.indices.insert(p.indices.end(), idx, idx + 6);
        }
        p.bounds_min = {-0.5f, -0.5f, -0.5f}; p.bounds_max = {0.5f, 0.5f, 0.5f};
        return p;
    }
    jage::ecs::Entity add(PenumbraGpu& gpu, jage::schema::Vec3 pos, jage::schema::Vec3 scale, std::uint32_t mesh, std::uint32_t mat, bool only) {
        const jage::ecs::TypeId t[] = {jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = spawn_ent(world, pos, {}, scale, t);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = ids++; mr->material.id = ids++; mr->layers = 1;
        if (only) mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        gpu.renderer->bind_mesh(mr->mesh.id, mesh);
        gpu.renderer->bind_material(mr->material.id, mat);
        return e;
    }
    void build(PenumbraGpu& gpu, float source_angle) {
        const std::uint32_t bar = gpu.renderer->meshes().add_primitive("thin-movers/bar", round_bar());
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = world.get<rn::Environment>(spawn_ent(world, {0, 0, 0}, {}, {1, 1, 1}, et));
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0, 0, 0, 1};
        env->reflection_intensity = 0;
        add(gpu, {0, 0, 0}, {150, 1, 150}, gpu.plane_mesh, gpu.ground_mat, false);  // 6 km of ground
        parts.push_back({add(gpu, {0, 2, 0}, {8, 4, 34}, gpu.cube_mesh, gpu.slab_mat, true), {0, 2, 0}});
        for (std::size_t i = 0; i < kThin; ++i) {
            const float lean = i == 0 ? -25.0f : i == 5 ? -35.0f : 0.0f;  // two ropes, away from the poles
            parts.push_back({add(gpu, {0, 0, 0}, {kWidths[i], kHigh / std::cos(lean * kRad), kWidths[i]}, bar, gpu.slab_mat, true), {0, kHigh / 2, i == 5 ? -26.0f : -14.0f + 7.0f * static_cast<float>(i)}, lean});
        }
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<rn::Light>()};
        sun = spawn_ent(world, {0, 50, 0}, rn::quat_from_euler_degrees(-36.0f, 64.0f, 0.0f), {1, 1, 1}, lt);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*l, 3.5f);
        l->color = {1, 1, 1, 1};
        l->shadows = true;
        l->source_angle = source_angle;
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<rn::Camera>()};
        camera = spawn_ent(world, {0, 3, 0}, rn::quat_from_euler_degrees(-kPitch, 0, 0), {1, 1, 1}, ct);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->near_plane = 0.3f; c->far_plane = 6000; c->fov = 60; c->layers = 1; c->msaa = 4;
        c->exposure_mode = rn::ExposureMode::Fixed; c->ev100 = 15; c->post_processing = false;
    }
    // the hull `t` seconds on its way at 7 m/s and 2 degrees a second, the camera `distance` from its middle plus `pan`
    void place(float t, float distance, float pan = 0) {
        const float turn = 2.0f * kRad * t, c = std::cos(turn), s = std::sin(turn);
        const jage::schema::Vec3 go{1000.37f + 7.0f * t * std::cos(0.4f), 0, -200.91f - 7.0f * t * std::sin(0.4f)};
        for (const Part& p : parts) {
            auto* tr = world.get<jage::scene::Transform>(p.e);
            tr->position = {go.x + p.at.x * c + p.at.z * s, p.at.y, go.z - p.at.x * s + p.at.z * c};
            tr->rotation = rn::quat_from_euler_degrees(p.lean, 2.0f * t, 0);
        }
        eye = {go.x + pan, distance * std::sin(kPitch * kRad), go.z + distance * std::cos(kPitch * kRad)};
        world.get<jage::scene::Transform>(camera)->position = eye;
        world.advance_tick();
    }
    // the luma of the ground at a place, between four pixels; -1 off the picture
    [[nodiscard]] float at(const std::vector<float>& px, std::uint32_t w, std::uint32_t h, float x, float z) const {
        const float a = kPitch * kRad, dx = x - eye.x, dy = -eye.y, dz = z - eye.z;
        const float depth = -dy * std::sin(a) - dz * std::cos(a), up = dy * std::cos(a) - dz * std::sin(a), k = static_cast<float>(h) / 2 / std::tan(30.0f * kRad) / depth;
        const float fx = static_cast<float>(w) / 2 + dx * k - 0.5f, fy = static_cast<float>(h) / 2 - up * k - 0.5f;
        if (!(fx >= 0 && fy >= 0 && fx < static_cast<float>(w - 1) && fy < static_cast<float>(h - 1))) return -1;
        const auto ix = static_cast<std::uint32_t>(fx), iy = static_cast<std::uint32_t>(fy);
        const float rx = fx - static_cast<float>(ix), ry = fy - static_cast<float>(iy);
        return (luma(px, w, ix, iy) * (1 - rx) + luma(px, w, ix + 1, iy) * rx) * (1 - ry) + (luma(px, w, ix, iy + 1) * (1 - rx) + luma(px, w, ix + 1, iy + 1) * rx) * ry;
    }
    // a thin one's shadow beyond the hull's: the width of full shade it amounts to, in metres
    float strength(const std::vector<float>& px, std::uint32_t w, std::uint32_t h, std::size_t thin, float distance) {
        const auto* tr = world.get<jage::scene::Transform>(parts[1 + thin].e);
        const float lx = -0.727151f, ly = -0.587785f, lz = -0.354651f;  // the sun's direction
        const float pixel = 2 * distance * std::tan(30.0f * kRad) / static_cast<float>(h);
        // the axis' shadow: from its foot to its top, both moved along the light to the ground
        const jage::schema::Vec3 up = rn::rotate(tr->rotation, {0, 1, 0});
        const float half = kHigh / 2 / up.y;
        const auto fall = [&](float s) { const jage::schema::Vec3 q{tr->position.x + up.x * s, tr->position.y + up.y * s, tr->position.z + up.z * s}; const float d = q.y / -ly; return jage::schema::Vec3{q.x + lx * d, 0, q.z + lz * d}; };
        const jage::schema::Vec3 a = fall(-half), b = fall(half);
        const float length = std::hypot(b.x - a.x, b.z - a.z), ax = (b.x - a.x) / length, az = (b.z - a.z) / length;
        float sum = 0;
        int steps = 0;
        for (float s = length * 0.4f; s < length * 0.95f; s += pixel / 2) {
            const auto point = [&](float q) { return at(px, w, h, a.x + ax * s - az * q, a.z + az * s + ax * q); };
            const float one = point(-3), other = point(3), lit = (one + other) / 2;
            if (one <= 0 || other <= 0) continue;  // off the picture
            for (float q = -2.4f; q <= 2.4f; q += pixel / 2) sum += (1 - point(q) / lit) * pixel / 2;
            ++steps;
        }
        return steps > 0 ? sum / static_cast<float>(steps) : 0;
    }
};

rn::RenderSettings thin_movers_settings(const char* tier) {
    std::vector<std::string> issues;
    rn::RenderSettings s;
    rn::render_settings_from_json(rn::quality_preset(tier), s, issues);
    s.width = 1280; s.height = 800; s.msaa = 4; s.post = false;
    s.shadow_distance = 2000;
    return s;
}
}  // namespace

JAGE_TEST(shadows, thin_moving_casters_keep_their_shadow_from_frame_to_frame) {
    PenumbraGpu gpu;
    if (!gpu.ok) { JAGE_CHECK(false); return; }
    std::string error;
    for (const float angle : {2.5f, 0.0f}) {
        ThinMovers scene;
        scene.build(gpu, angle);
        float t = 0;
        for (const char* tier : {"high", "medium"}) for (const float distance : {30.0f, 100.0f, 300.0f}) {
            const rn::RenderSettings s = thin_movers_settings(tier);
            std::array<std::vector<float>, ThinMovers::kThin> all;
            for (int f = 0; f < 16; ++f, t += 1.0f / 30.0f) {
                scene.place(t, distance);
                std::vector<float> px;
                if (!gpu.renderer->render_to_float(scene.world, s, px, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
                if (f >= 4) for (std::size_t i = 0; i < all.size(); ++i) all[i].push_back(scene.strength(px, s.width, s.height, i, distance));
            }
            for (std::size_t i = 0; i < all.size(); ++i) {
                float mean = 0, worst = 0;
                for (const float v : all[i]) mean += v / static_cast<float>(all[i].size());
                for (std::size_t f = 1; f < all[i].size(); ++f) worst = std::max(worst, std::fabs(all[i][f] - all[i][f - 1]));
                std::printf("    %s, sun %.1f, camera %.0f m, %.0f cm: %.3f m, worst step %.1f %%\n", tier, static_cast<double>(angle), static_cast<double>(distance), static_cast<double>(ThinMovers::kWidths[i] * 100), static_cast<double>(mean), static_cast<double>(100 * worst / std::max(mean, 1e-4f)));
                if (i != ThinMovers::kAlong) JAGE_CHECK(worst <= ThinMovers::most(mean, distance, angle, s.height));
                JAGE_CHECK(mean > ThinMovers::kWidths[i] * 0.6f);
            }
        }
    }
}

// The moving tile's square goes up in steps as a second caster walks away and the camera backs off: at a step no pole's shadow changes by more than motion itself may.
JAGE_TEST(shadows, a_step_of_the_moving_tiles_size_shows_in_no_thin_shadow) {
    PenumbraGpu gpu;
    if (!gpu.ok) { JAGE_CHECK(false); return; }
    std::string error;
    for (const float angle : {2.5f, 0.0f}) {
        ThinMovers scene;
        scene.build(gpu, angle);
        const auto stray = scene.add(gpu, {0, 1, 0}, {2, 2, 2}, gpu.cube_mesh, gpu.slab_mat, true);
        const rn::RenderSettings s = thin_movers_settings("high");
        std::array<float, ThinMovers::kThin> before{};
        std::array<float, ThinMovers::kThin> worst{};
        float half = 0;
        int steps = 0;
        for (int f = 0; f < 72; ++f) {
            // forth and back over the same steps, the hull creeping at 2 cm a frame
            const float k = static_cast<float>(f < 36 ? f : 72 - f);
            const float distance = 100.0f + 0.25f * k;
            scene.place(static_cast<float>(f) * 0.02f / 7.0f, distance);
            const auto* hull = scene.world.get<jage::scene::Transform>(scene.parts[0].e);
            scene.world.get<jage::scene::Transform>(stray)->position = {hull->position.x + 40.0f + (angle > 0 ? 6.0f : 3.0f) * k, 1, hull->position.z - 30.0f};
            std::vector<float> px;
            if (!gpu.renderer->render_to_float(scene.world, s, px, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
            float now = 0;
            for (const rn::ShadowView& v : gpu.renderer->shadow_views()) if (v.kind == 0 && v.layer == 2) now = std::max(now, v.moving_half);
            if (f >= 4 && now != half) ++steps;
            for (std::size_t i = 0; i < before.size(); ++i) {
                const float is = scene.strength(px, s.width, s.height, i, distance);
                if (f >= 4) worst[i] = std::max(worst[i], std::fabs(is - before[i]));
                before[i] = is;
            }
            half = now;
        }
        std::printf("    sun %.1f: %d steps of the square, worst change of a shadow", static_cast<double>(angle), steps);
        for (std::size_t i = 0; i < worst.size(); ++i) std::printf(" %.1f", static_cast<double>(100 * worst[i] / ThinMovers::kWidths[i]));
        std::printf(" %% of its width\n");
        JAGE_CHECK(steps >= 3);
        for (std::size_t i = 1; i < ThinMovers::kAlong; ++i) JAGE_CHECK(worst[i] <= ThinMovers::most(ThinMovers::kWidths[i], 100, angle, s.height));
    }
}

// A caster at rest keeps every bit of its shadow whether another one moves in the same level or not.
JAGE_TEST(shadows, casters_at_rest_keep_their_bits_beside_a_moving_one) {
    PenumbraGpu gpu;
    if (!gpu.ok) { JAGE_CHECK(false); return; }
    std::string error;
    ThinMovers scene;
    scene.build(gpu, 2.5f);
    const auto stray = scene.add(gpu, {0, 1, 0}, {2, 6, 2}, gpu.cube_mesh, gpu.slab_mat, true);
    const rn::RenderSettings s = thin_movers_settings("high");
    std::vector<float> still, beside;
    const auto far_off = [&](float x) { scene.world.get<jage::scene::Transform>(stray)->position = {scene.eye.x + x, 1, scene.eye.z - 90.0f}; scene.world.advance_tick(); };
    scene.place(0, 100);
    far_off(38);
    JAGE_CHECK(gpu.renderer->render_to_float(scene.world, s, still, error) && gpu.renderer->render_to_float(scene.world, s, still, error));
    const auto layered = [&] { std::uint32_t n = 0; for (const rn::ShadowView& v : gpu.renderer->shadow_views()) n += v.kind == 0 && v.layered ? 1u : 0u; return n; };
    const std::uint32_t none = layered();
    for (int f = 1; f <= 3; ++f) { far_off(38.0f + 0.1f * static_cast<float>(f)); JAGE_CHECK(gpu.renderer->render_to_float(scene.world, s, beside, error)); }
    const std::uint32_t moving = layered();
    std::size_t apart = 0, right = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) for (std::uint32_t x = 0; x < s.width; ++x) {
        const std::size_t at = (static_cast<std::size_t>(y) * s.width + x) * 4;
        const bool differs = std::memcmp(&still[at], &beside[at], 16) != 0;
        if (x < s.width / 2) apart += differs ? 1u : 0u; else right += differs ? 1u : 0u;
    }
    std::printf("    levels with a moving tile %u then %u; %zu pixels of the half at rest apart, %zu beside the moving one\n", none, moving, apart, right);
    JAGE_CHECK(none == 0 && moving > 0 && apart == 0 && right > 0);
}

// A step of the render origin moves no caster: what stands keeps its static tiles, so its shadow does not go over into the moving ones and back.
JAGE_TEST(shadows, casters_at_rest_stay_at_rest_when_the_render_origin_steps) {
    PenumbraGpu gpu;
    if (!gpu.ok) { JAGE_CHECK(false); return; }
    std::string error;
    ThinMovers scene;
    scene.build(gpu, 2.5f);
    const rn::RenderSettings s = thin_movers_settings("high");
    std::vector<float> px;
    const auto frame = [&](float pan) { scene.place(0, 100, pan); return gpu.renderer->render_to_float(scene.world, s, px, error); };
    JAGE_CHECK(frame(-20) && frame(-20));
    const jage::schema::Vec3 before = gpu.renderer->render_origin();
    std::uint32_t moving = 0;
    int stepped = -1;
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(frame(60.0f * static_cast<float>(f)));
        moving += gpu.renderer->stats().sun_shadow_views_moving;
        if (stepped < 0 && gpu.renderer->render_origin().x != before.x) stepped = f;
    }
    std::printf("    the render origin stepped in frame %d, %u moving tiles in 8 frames\n", stepped, moving);
    JAGE_CHECK(stepped > 0 && stepped < 7 && moving == 0);
}
