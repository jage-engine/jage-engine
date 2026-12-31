#include "jage/renderer/contact_shadows_scene.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/contact_shadows.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#if JAGE_PRIVATE_TESTS
#include "private_scenes.hpp"
#endif

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace rg = jage::rendergraph;
namespace json = jage::core::json;

namespace {
struct ContactGpu {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    bool jobs_here = false;
    bool ok = false;

    ContactGpu() {
        r::DeviceDesc dd;
        device = r::create_device(dd);
        if (!device || device->capabilities().backend == r::Backend::Null) return;
        if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string err;
        ok = renderer->init(err);
    }
    ~ContactGpu() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
};

float luma(const std::vector<float>& px, std::uint32_t w, std::uint32_t x, std::uint32_t y) noexcept {
    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
    return 0.2126f * px[i] + 0.7152f * px[i + 1] + 0.0722f * px[i + 2];
}

// 3x3 pixel-to-pixel variation strictly inside the contact wedges of the 640x360 contact scene, away from their silhouettes.
void wedge_noise(const std::vector<float>& img, const std::vector<float>& mask_ref, std::uint32_t width, std::size_t& count, std::size_t& noisy, double& mean_dev) {
    count = 0;
    noisy = 0;
    double sum = 0.0;
    for (std::uint32_t y = 110; y <= 250; ++y) {
        for (std::uint32_t x = 80; x <= 560; ++x) {
            bool interior = true;
            for (int dy = -1; dy <= 1 && interior; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto ny = static_cast<std::size_t>(static_cast<int>(y) + dy);
                    const auto nx = static_cast<std::size_t>(static_cast<int>(x) + dx);
                    if (mask_ref[(ny * width + nx) * 4u] > 0.70f) { interior = false; break; }
                }
            if (!interior) continue;
            double avg = 0.0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto ny = static_cast<std::size_t>(static_cast<int>(y) + dy);
                    const auto nx = static_cast<std::size_t>(static_cast<int>(x) + dx);
                    avg += static_cast<double>(img[(ny * width + nx) * 4u]);
                }
            avg /= 9.0;
            const double dev = std::fabs(static_cast<double>(img[(static_cast<std::size_t>(y) * width + x) * 4u]) - avg);
            if (dev > 0.05) ++noisy;
            sum += dev;
            ++count;
        }
    }
    mean_dev = count > 0 ? sum / static_cast<double>(count) : 0.0;
}
}  // namespace

// Small caster on ground plane gets a contact shadow line at its foot that the shadow map alone misses.
JAGE_TEST(contactshadows, small_caster_on_ground_gets_contact_shadow_line_at_its_foot) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));

    rn::RenderSettings base = rn::test_scene_settings();
    base.width = 320; base.height = 180; base.msaa = 1; base.post = false;
    base.shadow_atlas = 2048;
    base.contact_shadows_temporal = false;

    // Off: shadow map alone.
    rn::RenderSettings s_off = base;
    s_off.depth_normals_prepass = false;
    s_off.contact_shadows = rn::ContactShadowsTier::Off;
    std::vector<float> lit_off;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_off, lit_off, err));

    // Medium: main directional contact shadows on.
    rn::RenderSettings s_med = base;
    s_med.depth_normals_prepass = true;
    s_med.contact_shadows = rn::ContactShadowsTier::Medium;
    std::vector<float> lit_med, dbg_med;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_med, lit_med, err));
    rn::RenderSettings s_dbg = s_med;
    s_dbg.debug_view = 21;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_med, err));

    // Band right at the center caster's foot (image center-right where oblique sun casts contact shadow).
    const std::uint32_t w = base.width;
    std::size_t off_shadowed = 0, on_shadowed = 0, dbg_shadowed = 0, newly_darkened = 0;
    const float ref_ground = luma(lit_off, w, 240, 145);
    JAGE_CHECK(ref_ground > 0.1f);
    for (std::uint32_t y = 85; y <= 118; ++y) {
        for (std::uint32_t x = 152; x <= 198; ++x) {
            const float lo = luma(lit_off, w, x, y);
            const float lm = luma(lit_med, w, x, y);
            const float dv = dbg_med[(static_cast<std::size_t>(y) * w + x) * 4u];
            if (lo < ref_ground * 0.5f) ++off_shadowed;
            if (lm < ref_ground * 0.5f) ++on_shadowed;
            if (dv < 0.5f) ++dbg_shadowed;
            if (lo >= ref_ground * 0.55f && lm < lo * 0.55f) ++newly_darkened;
        }
    }
    std::printf("    contact foot band: ref=%.3f off_sh=%zu on_sh=%zu dbg_sh=%zu newly_dark=%zu\n",
        static_cast<double>(ref_ground), off_shadowed, on_shadowed, dbg_shadowed, newly_darkened);
    JAGE_CHECK(dbg_shadowed >= 15);
    JAGE_CHECK(newly_darkened >= 15);
    JAGE_CHECK(on_shadowed >= off_shadowed + 15);
}

// Thin 1.5 cm vertical fin 0.60 m in front of a wall must not cast a false contact shadow onto the wall behind it,
// while moving the same fin within thickness (3 cm in front of the wall) must cast a real contact shadow there.
JAGE_TEST(contactshadows, thin_object_does_not_cast_false_shadow_beyond_its_thickness) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::ThinFin, scene, err));

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.contact_shadow_thickness = 0.04f;
    s.contact_shadows_temporal = false;
    s.debug_view = 21;

    std::vector<float> dbg_far;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, dbg_far, err));

    // Backdrop wall pixels beside the fin's silhouette must remain unshadowed (diff ~0.55 m >> 0.04 m thickness).
    std::size_t false_dark = 0;
    for (std::uint32_t y = 55; y <= 125; ++y) {
        for (std::uint32_t x = 185; x <= 265; ++x) {
            const float v = dbg_far[(static_cast<std::size_t>(y) * s.width + x) * 4u];
            if (v < 0.95f) ++false_dark;
        }
    }
    // Positive control: move the same fin 3 cm in front of the wall (z = -0.57 vs wall front z = -0.60).
    jage::scene::Transform* fin_t = world.get<jage::scene::Transform>(scene.caster);
    JAGE_CHECK(fin_t != nullptr);
    fin_t->position.z = -0.57f;
    world.advance_tick();
    std::vector<float> dbg_close;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, dbg_close, err));
    std::size_t close_dark = 0;
    for (std::uint32_t y = 55; y <= 125; ++y) {
        for (std::uint32_t x = 175; x <= 265; ++x) {
            const float v = dbg_close[(static_cast<std::size_t>(y) * s.width + x) * 4u];
            if (v < 0.5f) ++close_dark;
        }
    }
    std::printf("    thin-fin: far_false_dark=%zu close_dark=%zu\n", false_dark, close_dark);
    JAGE_CHECK(false_dark == 0);
    JAGE_CHECK(close_dark >= 20);
}

// Low tier runs no march and leaves depth-normals prepass off; medium and high enable the prepass by default.
JAGE_TEST(contactshadows, tier_presets_and_low_tier_zero_march_passes) {
    // Check preset defaults for low, medium, and high.
    std::vector<std::string> issues;
    rn::RenderSettings low, med, high;
    rn::render_settings_from_json(rn::quality_preset("low"), low, issues);
    rn::render_settings_from_json(rn::quality_preset("medium"), med, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), high, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(!low.depth_normals_prepass && low.contact_shadows == rn::ContactShadowsTier::Off);
    JAGE_CHECK(med.depth_normals_prepass && med.contact_shadows == rn::ContactShadowsTier::Medium);
    JAGE_CHECK(high.depth_normals_prepass && high.contact_shadows == rn::ContactShadowsTier::High);

    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));

    auto run_graph = [&](const rn::RenderSettings& settings, std::size_t& cs_passes, std::size_t& dn_passes) {
        r::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "cs-tier-target";
        const r::TextureHandle target = gpu.device->create_texture(td);
        rg::Graph graph(*gpu.device);
        gpu.device->begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "cs-tier-target");
        gpu.renderer->render(world, graph, id, settings);
        graph.export_resource(id, r::ResourceState::Common);
        JAGE_CHECK(graph.compile());
        graph.execute();
        gpu.device->end_frame();
        gpu.device->wait_idle();
        cs_passes = dn_passes = 0;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            if (p.name.starts_with("contact-shadows")) ++cs_passes;
            if (p.name == "depth-normals") ++dn_passes;
        }
        graph.release();
        gpu.device->destroy(target);
    };

    // Low tier: 0 contact-shadow passes, 0 depth-normals passes, debug view 21 is uniformly 1.
    rn::RenderSettings s = low;
    s.width = 240; s.height = 135; s.msaa = 1; s.post = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
    s.render_scale = 1.0f;
    std::size_t cs_passes = 99, dn_passes = 99;
    run_graph(s, cs_passes, dn_passes);
    JAGE_CHECK(cs_passes == 0 && dn_passes == 0);
    JAGE_CHECK(!gpu.renderer->stats().depth_normals && gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::Off && gpu.renderer->stats().contact_shadow_lights == 0);
    rn::RenderSettings s_dbg = s;
    s_dbg.debug_view = 21;
    std::vector<float> dbg_low;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_low, err));
    // Ground pixels (lower half) draw debug view 21 uniformly 1 when off (sky pixels draw background clear color).
    float min_ground_dbg = 1.0f;
    for (std::uint32_t y = s.height / 2u; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x)
            min_ground_dbg = std::min(min_ground_dbg, dbg_low[(static_cast<std::size_t>(y) * s.width + x) * 4u]);
    JAGE_CHECK(min_ground_dbg >= 0.99f);

    // Medium tier: depth-normals prepass runs even when contact_shadows is explicitly turned off (default on).
    rn::RenderSettings s_med_prepass = med;
    s_med_prepass.width = 240; s_med_prepass.height = 135; s_med_prepass.msaa = 1; s_med_prepass.post = false; s_med_prepass.scene_clipmap = rn::SceneClipmapTier::Off;
    s_med_prepass.contact_shadows = rn::ContactShadowsTier::Off;
    run_graph(s_med_prepass, cs_passes, dn_passes);
    JAGE_CHECK(cs_passes == 0 && dn_passes == 1 && gpu.renderer->stats().depth_normals);

    // Medium tier with contact shadows: prepass + main contact shadow pass.
    rn::RenderSettings s_med = med;
    s_med.width = 240; s_med.height = 135; s_med.msaa = 1; s_med.post = false; s_med.scene_clipmap = rn::SceneClipmapTier::Off;
    run_graph(s_med, cs_passes, dn_passes);
    JAGE_CHECK(cs_passes >= 1 && dn_passes == 1 && gpu.renderer->stats().depth_normals && gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::Medium);

    // High tier: prepass + contact shadows.
    rn::RenderSettings s_high = high;
    s_high.width = 240; s_high.height = 135; s_high.msaa = 1; s_high.post = false; s_high.scene_clipmap = rn::SceneClipmapTier::Off;
    run_graph(s_high, cs_passes, dn_passes);
    JAGE_CHECK(cs_passes >= 1 && dn_passes == 1 && gpu.renderer->stats().depth_normals && gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::High);
}

// High tier marches up to 4 brightest local lights while Medium tier marches only the main directional light.
JAGE_TEST(contactshadows, high_tier_marches_up_to_four_local_lights_medium_marches_only_sun) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::LocalLights, scene, err));

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.depth_normals_prepass = true;
    s.shadow_atlas = 512;
    s.local_shadow_resolution = 64;  // coarse lamp faces, so their shadow maps miss the contact the march finds
    s.contact_shadows_temporal = false;

    // Medium: 0 local lights marched.
    s.contact_shadows = rn::ContactShadowsTier::Medium;
    std::vector<float> lit_med;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, lit_med, err));
    JAGE_CHECK(gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::Medium);
    JAGE_CHECK(gpu.renderer->stats().contact_shadow_lights == 0);

    // High: 4 local lights marched (5 exist in the scene, capped at 4 brightest).
    s.contact_shadows = rn::ContactShadowsTier::High;
    std::vector<float> lit_high, dbg_high;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, lit_high, err));
    JAGE_CHECK(gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::High);
    JAGE_CHECK(gpu.renderer->stats().contact_shadow_lights == 4);

    rn::RenderSettings s_dbg = s;
    s_dbg.debug_view = 21;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_high, err));

    // Debug view 21 puts local0..1 min in G and local2..3 min in B; both pairs must shadow pixels near the 4 casters.
    std::size_t local_g_dark = 0, local_b_dark = 0, lit_darkened = 0;
    for (std::uint32_t y = 65; y <= 125; ++y) {
        for (std::uint32_t x = 35; x <= 285; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4u;
            if (dbg_high[i + 1] < 0.5f) ++local_g_dark;
            if (dbg_high[i + 2] < 0.5f) ++local_b_dark;
            const float lm = luma(lit_med, s.width, x, y);
            const float lh = luma(lit_high, s.width, x, y);
            if (lm > 0.05f && lh < lm * 0.75f) ++lit_darkened;
        }
    }
    std::printf("    local-lights: g_dark=%zu b_dark=%zu lit_darkened=%zu\n", local_g_dark, local_b_dark, lit_darkened);
    JAGE_CHECK(local_g_dark >= 10);
    JAGE_CHECK(local_b_dark >= 10);
    JAGE_CHECK(lit_darkened >= 20);
}

// Lights with shadows disabled must draw bit-identical output whether contact shadows are High or Off.
JAGE_TEST(contactshadows, unshadowed_light_casts_zero_contact_shadow) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    {
        jage::ecs::World world;
        rn::ContactShadowScene scene;
        std::string err;
        JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));
        world.get<rn::Light>(scene.sun)->shadows = false;
        world.advance_tick();
        rn::RenderSettings s_off = rn::test_scene_settings();
        s_off.width = 240; s_off.height = 135; s_off.msaa = 1; s_off.post = false;
        s_off.depth_normals_prepass = false;
        s_off.contact_shadows = rn::ContactShadowsTier::Off;
        rn::RenderSettings s_high = s_off;
        s_high.depth_normals_prepass = true;
        s_high.contact_shadows = rn::ContactShadowsTier::High;
        s_high.contact_shadows_temporal = false;
        std::vector<float> lit_off, lit_high;
        JAGE_CHECK(gpu.renderer->render_to_float(world, s_off, lit_off, err));
        JAGE_CHECK(gpu.renderer->render_to_float(world, s_high, lit_high, err));
        JAGE_CHECK(gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::Off);
        JAGE_CHECK(gpu.renderer->stats().contact_shadow_lights == 0);
        JAGE_CHECK(lit_high == lit_off);
    }
    {
        jage::ecs::World world;
        rn::ContactShadowScene scene;
        std::string err;
        JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::LocalLights, scene, err));
        for (jage::ecs::Entity l : scene.local_lights) world.get<rn::Light>(l)->shadows = false;
        world.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 240; s.height = 135; s.msaa = 1; s.post = false;
        s.depth_normals_prepass = true;
        s.contact_shadows_temporal = false;
        s.contact_shadows = rn::ContactShadowsTier::High;
        s.debug_view = 21;
        std::vector<float> dbg_high;
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, dbg_high, err));
        JAGE_CHECK(gpu.renderer->stats().contact_shadows == rn::ContactShadowsTier::High);
        JAGE_CHECK(gpu.renderer->stats().contact_shadow_lights == 0);
        // Debug view 21 is greyscale (R == G == B) when no local lights cast shadows.
        for (std::size_t i = 0; i < dbg_high.size(); i += 4)
            JAGE_CHECK(std::fabs(dbg_high[i] - dbg_high[i + 1]) < 1e-4f && std::fabs(dbg_high[i] - dbg_high[i + 2]) < 1e-4f);
    }
}

// Flat ground under a grazing 5-degree light stays free of self-shadow acne, and shadows fade at screen edges and march end.
JAGE_TEST(contactshadows, flat_ground_grazing_light_has_no_acne_and_edge_and_march_end_fade) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const std::uint32_t plane = gpu.renderer->meshes().add_primitive("cs-flat/plane", rn::make_plane(80.0f, 4));
    const std::uint32_t cube = gpu.renderer->meshes().add_primitive("cs-flat/cube", rn::make_cube(1.0f));
    rn::GpuMaterial gm;
    gm.sampler = gpu.renderer->textures().sampler();
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.6f;
    gm.smoothness = 0.15f;
    const std::uint32_t mat = gpu.renderer->materials().add("cs-flat/mat", gm, "Lit", false, false);

    jage::ecs::World world;
    auto add_mesh = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, std::uint32_t mesh, std::uint64_t id) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = pos; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id; mr->material.id = id + 100u; mr->layers = 1;
        gpu.renderer->bind_mesh(mr->mesh.id, mesh);
        gpu.renderer->bind_material(mr->material.id, mat);
        return e;
    };
    (void)add_mesh({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, plane, 93001);
    const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity env_e = world.create(env_t);
    world.get<rn::Environment>(env_e)->ambient_mode = rn::AmbientMode::Flat;
    const jage::ecs::TypeId light_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun_e = world.create(light_t);
    world.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-5.0f, -68.0f, 0.0f);
    rn::Light* sun = world.get<rn::Light>(sun_e);
    sun->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sun, 3.0f);
    sun->shadows = true;
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam_e = world.create(cam_t);
    rn::Camera* cam = world.get<rn::Camera>(cam_e);
    cam->fov = 40.0f; cam->near_plane = 0.05f; cam->far_plane = 50.0f; cam->layers = 1; cam->msaa = 1;
    cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 15.0f; cam->post_processing = false;
    rn::ContactShadowScene cs_cam;
    cs_cam.camera = cam_e;
    cs_cam.eye = {0.0f, 0.55f, 1.4f};
    cs_cam.target = {0.0f, 0.0f, 0.0f};
    rn::place_contact_shadow_camera(world, cs_cam, 0.0f);
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.contact_shadows_temporal = false;
    s.debug_view = 21;
    std::string err;
    std::vector<float> dbg_flat;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, dbg_flat, err));
    std::size_t acne = 0;
    for (std::uint32_t y = s.height / 2u + 5u; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x)
            if (dbg_flat[(static_cast<std::size_t>(y) * s.width + x) * 4u] < 0.95f) ++acne;
    JAGE_CHECK(acne == 0);

    // Long horizontal X-bar crossing the left 5% edge with a yaw-180 sun casting straight toward +Z:
    // its contact wedge runs parallel to the left edge across u=0..0.25 and has a 0.44 m geometric shadow (> 0.25 m ray).
    world.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-20.0f, 180.0f, 0.0f);
    (void)add_mesh({-0.75f, 0.08f, -0.05f}, {0.70f, 0.16f, 0.08f}, cube, 93002);
    world.advance_tick();
    s.contact_shadow_length = 0.25f;
    std::vector<float> dbg_edge;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, dbg_edge, err));
    // Edge fade: along the wedge rows, outer 1% columns (x = 0..2) stay > 0.90 while 10% inside (x = 32..64) darkens < 0.50.
    std::size_t outer_dark = 0, inside_dark = 0, near_dark = 0, end_fade_mid = 0, far_dark = 0;
    float outer_min = 1.0f;
    for (std::uint32_t y = 85u; y < s.height; ++y) {
        for (std::uint32_t x = 0u; x < 3u; ++x) {
            const float v = dbg_edge[(static_cast<std::size_t>(y) * s.width + x) * 4u];
            outer_min = std::min(outer_min, v);
            if (v <= 0.90f) ++outer_dark;
        }
        for (std::uint32_t x = 32u; x < 64u; ++x) {
            const float v = dbg_edge[(static_cast<std::size_t>(y) * s.width + x) * 4u];
            if (v < 0.50f) ++inside_dark;
            if (v < 0.20f) ++near_dark;
            if (v > 0.20f && v < 0.80f) ++end_fade_mid;
        }
        for (std::uint32_t x = 40u; x < 64u; ++x) {
            if (y >= 155u && dbg_edge[(static_cast<std::size_t>(y) * s.width + x) * 4u] < 0.99f) ++far_dark;
        }
    }
    std::printf("    grazing/edge/end: acne=%zu outer_min=%.3f outer_dark=%zu inside_dark=%zu near_dark=%zu end_fade_mid=%zu far_dark=%zu\n",
                acne, static_cast<double>(outer_min), outer_dark, inside_dark, near_dark, end_fade_mid, far_dark);
    JAGE_CHECK(outer_dark == 0);
    JAGE_CHECK(inside_dark >= 15);
    JAGE_CHECK(near_dark >= 15);
    JAGE_CHECK(end_fade_mid >= 10);
    JAGE_CHECK(far_dark == 0);
}

// Transparent quads 3 mm (inside depth guard: material flag protects it) and 1 cm (pins tightened depth guard) above
// contact-shadowed ground keep their lighting with contact shadows High.
JAGE_TEST(contactshadows, transparent_quad_over_shadowed_ground_keeps_its_lighting) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));

    const std::uint32_t quad_mesh = gpu.renderer->meshes().add_primitive("cs-trans/quad", rn::make_cube(1.0f));
    rn::GpuMaterial tm;
    tm.sampler = gpu.renderer->textures().sampler();
    tm.base_color[0] = tm.base_color[1] = tm.base_color[2] = 0.72f;
    tm.base_color[3] = 1.0f;
    tm.smoothness = 0.1f;
    tm.flags = 8u;  // kFlagTransparent
    const std::uint32_t mat_trans = gpu.renderer->materials().add("cs-trans/mat", tm, "Lit", true, false);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};

    rn::RenderSettings base = rn::test_scene_settings();
    base.width = 320; base.height = 180; base.msaa = 1; base.post = false;
    base.contact_shadows_temporal = false;
    rn::RenderSettings s_off = base;
    s_off.depth_normals_prepass = false; s_off.contact_shadows = rn::ContactShadowsTier::Off;
    rn::RenderSettings s_high = base;
    s_high.depth_normals_prepass = true; s_high.contact_shadows = rn::ContactShadowsTier::High;
    rn::RenderSettings s_dbg = s_high;
    s_dbg.debug_view = 21;

    std::vector<float> lit_no_quad, dbg_no_quad;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_off, lit_no_quad, err));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_no_quad, err));

    auto check_height = [&](float y_height, const char* label) {
        const jage::ecs::Entity quad = world.create(types);
        jage::scene::Transform* qt = world.get<jage::scene::Transform>(quad);
        qt->position = {0.10f, y_height, 0.06f};
        qt->scale = {0.26f, 0.001f, 0.26f};
        rn::MeshRenderer* qmr = world.get<rn::MeshRenderer>(quad);
        qmr->mesh.id = 94001; qmr->material.id = 94002; qmr->layers = 1;
        qmr->shadow_casting_mode = rn::ShadowCastingMode::Off;
        gpu.renderer->bind_mesh(qmr->mesh.id, quad_mesh);
        gpu.renderer->bind_material(qmr->material.id, mat_trans);
        world.advance_tick();

        std::vector<float> lit_off, lit_high, dbg_high;
        JAGE_CHECK(gpu.renderer->render_to_float(world, s_off, lit_off, err));
        JAGE_CHECK(gpu.renderer->render_to_float(world, s_high, lit_high, err));
        JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_high, err));

        std::size_t quad_over_shadow = 0, quad_changed = 0, quad_dbg_dark = 0;
        for (std::uint32_t y = 60; y <= 140; ++y) {
            for (std::uint32_t x = 140; x <= 230; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * base.width + x) * 4u;
                const bool is_quad = std::fabs(luma(lit_off, base.width, x, y) - luma(lit_no_quad, base.width, x, y)) > 0.03f;
                const bool ground_shadowed = dbg_no_quad[i] < 0.7f;
                if (is_quad && ground_shadowed) {
                    ++quad_over_shadow;
                    if (std::fabs(luma(lit_high, base.width, x, y) - luma(lit_off, base.width, x, y)) > 1e-4f) ++quad_changed;
                    if (dbg_high[i] < 0.99f) ++quad_dbg_dark;
                }
            }
        }
        std::printf("    transparent %s over shadow: overlap=%zu changed=%zu dbg_dark=%zu\n", label, quad_over_shadow, quad_changed, quad_dbg_dark);
        JAGE_CHECK(quad_over_shadow >= 10);
        JAGE_CHECK(quad_changed == 0);
        JAGE_CHECK(quad_dbg_dark == 0);
        world.destroy(quad);
        world.advance_tick();
    };
    check_height(0.003f, "3mm");
    check_height(0.010f, "1cm");
}

// Orthographic camera stays single-sample (still_frames() == 1, matching AO without perspective reprojection) and shadows the foot.
JAGE_TEST(contactshadows, orthographic_camera_gets_contact_shadow_at_foot) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));
    rn::Camera* cam = world.get<rn::Camera>(scene.camera);
    cam->orthographic = true;
    cam->ortho_size = 0.55f;
    world.advance_tick();

    rn::RenderSettings base = rn::test_scene_settings();
    base.width = 320; base.height = 180; base.msaa = 1; base.post = false;
    rn::RenderSettings s_off = base;
    s_off.depth_normals_prepass = false; s_off.contact_shadows = rn::ContactShadowsTier::Off;
    rn::RenderSettings s_high = base;
    s_high.depth_normals_prepass = true; s_high.contact_shadows = rn::ContactShadowsTier::High;
    s_high.contact_shadows_temporal = true;
    rn::RenderSettings s_dbg = s_high;
    s_dbg.debug_view = 21;

    std::vector<float> lit_off, lit_high, dbg_high;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_off, lit_off, err));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_high, lit_high, err));
    JAGE_CHECK(gpu.renderer->still_frames() == 1u);
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_dbg, dbg_high, err));

    const float ref_ground = luma(lit_off, base.width, 260, 145);
    std::size_t dbg_dark = 0, newly_dark = 0;
    for (std::uint32_t y = 60; y <= 135; ++y) {
        for (std::uint32_t x = 140; x <= 215; ++x) {
            const float lo = luma(lit_off, base.width, x, y);
            const float lh = luma(lit_high, base.width, x, y);
            if (dbg_high[(static_cast<std::size_t>(y) * base.width + x) * 4u] < 0.5f) ++dbg_dark;
            if (lo >= ref_ground * 0.55f && lh < lo * 0.55f) ++newly_dark;
        }
    }
    std::printf("    ortho foot band: dbg_dark=%zu newly_dark=%zu\n", dbg_dark, newly_dark);
    JAGE_CHECK(dbg_dark >= 15);
    JAGE_CHECK(newly_dark >= 15);
}

// Temporal stability, hatching reduction, determinism, still_frames, and settings JSON round-trip.
JAGE_TEST(contactshadows, temporal_stability_determinism_and_settings_round_trip) {
    // JSON round-trip.
    rn::RenderSettings def;
    JAGE_CHECK(def.depth_normals_prepass && def.contact_shadows == rn::ContactShadowsTier::High);
    rn::RenderSettings parsed;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::render_settings_to_json(def), parsed, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(parsed.depth_normals_prepass == def.depth_normals_prepass && parsed.contact_shadows == def.contact_shadows);
    JAGE_CHECK(std::fabs(parsed.contact_shadow_length - def.contact_shadow_length) < 1e-5f);
    JAGE_CHECK(std::fabs(parsed.contact_shadow_thickness - def.contact_shadow_thickness) < 1e-5f);
    JAGE_CHECK(parsed.contact_shadows_temporal == def.contact_shadows_temporal);

    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));

    // Bit-identical determinism with temporal off, and converged determinism over still_frames() with temporal on.
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 240; s.height = 135; s.msaa = 1; s.post = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.contact_shadows_temporal = false;
    s.debug_view = 21;
    std::vector<float> a, b;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, a, err));
    JAGE_CHECK(gpu.renderer->still_frames() == 1u);
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, b, err));
    JAGE_CHECK(a == b);

    s.contact_shadows_temporal = true;
    gpu.renderer->reset_history();
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, a, err));
    const std::uint32_t settle = gpu.renderer->still_frames();
    JAGE_CHECK(settle == 16u);
    for (std::uint32_t f = 1; f < settle; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, a, err));
    gpu.renderer->reset_history();
    for (std::uint32_t f = 0; f < settle; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, b, err));
    JAGE_CHECK(a == b);

    // Still-camera hatching reduction and convergence: after still_frames() (16) frames the 16-phase mean cuts 3x3 deviation
    // to at most a third of raw and stops changing (frame N+1 and frame N+16 are bit-identical to frame N).
    rn::RenderSettings s_hatch = s;
    s_hatch.width = 640; s_hatch.height = 360;
    s_hatch.contact_shadows_temporal = false;
    std::vector<float> raw_dbg, temp_dbg, temp_next, temp_plus16;
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_hatch, raw_dbg, err));
    s_hatch.contact_shadows_temporal = true;
    gpu.renderer->reset_history();
    for (std::uint32_t f = 0; f < settle; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s_hatch, temp_dbg, err));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s_hatch, temp_next, err));
    temp_plus16 = temp_next;
    for (int f = 1; f < 16; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s_hatch, temp_plus16, err));
    auto measure_wedge_noise = [&](const std::vector<float>& img, const std::vector<float>& mask_ref, std::size_t& count, std::size_t& noisy, double& mean_dev) {
        wedge_noise(img, mask_ref, s_hatch.width, count, noisy, mean_dev);
    };
    std::size_t wedge_px = 0, raw_noisy = 0, temp_noisy = 0;
    double raw_dev = 0.0, temp_dev = 0.0;
    measure_wedge_noise(raw_dbg, temp_dbg, wedge_px, raw_noisy, raw_dev);
    measure_wedge_noise(temp_dbg, temp_dbg, wedge_px, temp_noisy, temp_dev);
    float max_drift_1 = 0.0f, max_drift_16 = 0.0f;
    for (std::size_t i = 0; i < temp_dbg.size(); ++i) {
        max_drift_1 = std::max(max_drift_1, std::fabs(temp_next[i] - temp_dbg[i]));
        max_drift_16 = std::max(max_drift_16, std::fabs(temp_plus16[i] - temp_dbg[i]));
    }
    std::printf("    still hatching (%zu wedge interior px): raw_noisy=%zu (dev=%.4f) temporal16_noisy=%zu (dev=%.4f) drift1=%.6f drift16=%.6f\n",
                wedge_px, raw_noisy, raw_dev, temp_noisy, temp_dev, static_cast<double>(max_drift_1), static_cast<double>(max_drift_16));
    JAGE_CHECK(wedge_px >= 100);
    JAGE_CHECK(temp_noisy < raw_noisy);
    JAGE_CHECK(temp_dev <= raw_dev / 3.0 && temp_dev < 0.03);
    JAGE_CHECK(temp_next == temp_dbg && temp_plus16 == temp_dbg);

    // Temporal accumulation over a slow camera path stays stable in the foot band and free of NaNs.
    s.contact_shadows_temporal = true;
    gpu.renderer->reset_history();
    std::vector<float> prev, cur;
    double sum_diff = 0.0, sum_band_diff = 0.0;
    std::size_t diffs = 0;
    for (int f = 0; f < 10; ++f) {
        rn::place_contact_shadow_camera(world, scene, static_cast<float>(f) * 0.004f);
        world.advance_tick();
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, cur, err));
        for (float v : cur) JAGE_CHECK(std::isfinite(v));
        if (f >= 4) {
            double frame_diff = 0.0, band_diff = 0.0;
            std::size_t band_n = 0;
            for (std::size_t i = 0; i < cur.size(); i += 4) frame_diff += static_cast<double>(std::fabs(cur[i] - prev[i]));
            for (std::uint32_t y = 60; y <= 95; ++y)
                for (std::uint32_t x = 105; x <= 155; ++x) {
                    const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4u;
                    band_diff += static_cast<double>(std::fabs(cur[i] - prev[i]));
                    ++band_n;
                }
            sum_diff += frame_diff / static_cast<double>(s.width * s.height);
            sum_band_diff += band_diff / static_cast<double>(band_n);
            ++diffs;
        }
        prev = cur;
    }
    std::printf("    moving stability: whole=%.4f foot_band=%.4f\n", sum_diff / static_cast<double>(diffs), sum_band_diff / static_cast<double>(diffs));
    JAGE_CHECK(diffs > 0 && (sum_diff / static_cast<double>(diffs)) < 0.02);
    JAGE_CHECK((sum_band_diff / static_cast<double>(diffs)) < 0.06);

    // CLI smoke test.
    jage::platform::ProcessResult res;
    const std::string_view args[] = {"contact-shadows", "contact", "--tier", "medium", "--size", "160x90", "--no-temporal"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 0));
    JAGE_CHECK(res.stdout_text.find("tier medium") != std::string::npos);
}

namespace {
std::size_t pixels_apart(const std::vector<float>& a, const std::vector<float>& b, float tol) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); i += 4) if (std::fabs(a[i] - b[i]) > tol) ++n;
    return n;
}
float largest_apart(const std::vector<float>& a, const std::vector<float>& b) noexcept {
    float d = 0.0f;
    for (std::size_t i = 0; i < a.size() && i < b.size(); i += 4) d = std::max(d, std::fabs(a[i] - b[i]));
    return d;
}
rn::Mat4 box_world(float x, float y, float z, float sx, float sy, float sz) noexcept {
    rn::Mat4 m;
    m.at(0, 0) = sx; m.at(1, 1) = sy; m.at(2, 2) = sz;
    m.at(0, 3) = x; m.at(1, 3) = y; m.at(2, 3) = z;
    return m;
}
}  // namespace

// A camera rendering into a texture every frame leaves the main camera's convergence and hold as they are without it.
JAGE_TEST(contactshadows, a_render_texture_camera_leaves_the_main_camera_converging) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.debug_view = 21;
    std::vector<float> plain, plain_next, busy, busy_next;
    gpu.renderer->reset_history();
    for (int f = 0; f < 16; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, plain, err));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, plain_next, err));

    const std::uint64_t texture = gpu.renderer->create_render_texture("contact-shadows/minimap", 96, 54);
    JAGE_CHECK(texture != 0);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity minimap = world.create(types);
    *world.get<jage::scene::Transform>(minimap) = *world.get<jage::scene::Transform>(scene.camera);
    *world.get<rn::Camera>(minimap) = *world.get<rn::Camera>(scene.camera);
    world.get<rn::Camera>(minimap)->target_texture.id = texture;
    world.advance_tick();
    gpu.renderer->reset_history();
    for (int f = 0; f < 16; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, busy, err));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, busy_next, err));
    const std::vector<std::uint64_t> rendered = gpu.renderer->take_rendered_cameras();
    const float apart = largest_apart(plain, busy);
    std::printf("    render-texture camera: target renders=%zu largest difference to the plain frame %.6f, held %d\n", rendered.size(), static_cast<double>(apart),
                busy_next == busy ? 1 : 0);
    JAGE_CHECK(rendered.size() >= 17u);
    JAGE_CHECK(plain_next == plain);
    JAGE_CHECK(busy_next == busy);
    JAGE_CHECK(apart < 1e-3f);
}

// After the hold, every change that alters the contact shadow is followed: the frames after it match a fresh history of the changed scene.
JAGE_TEST(contactshadows, the_converged_hold_follows_every_change_of_the_contact_shadow) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));
    rn::RenderSettings base = rn::test_scene_settings();
    base.width = 320; base.height = 180; base.msaa = 1; base.post = false;
    base.contact_shadows = rn::ContactShadowsTier::High;
    base.debug_view = 21;

    rn::MeshRenderer* caster_mr = world.get<rn::MeshRenderer>(scene.caster);
    JAGE_CHECK(caster_mr != nullptr);
    const std::uint64_t cube_mesh = caster_mr->mesh.id, cube_material = caster_mr->material.id;
    float pose_x = 0.0f, drawn_x = 0.16f;
    bool script_draw = false;
    auto frame = [&](const rn::RenderSettings& st, std::vector<float>& out) {
        if (script_draw) {
            rn::DrawParams p;
            p.mesh = cube_mesh; p.material = cube_material;
            gpu.renderer->draw_mesh(p, box_world(drawn_x, 0.04f, 0.12f, 0.06f, 0.08f, 0.06f));
        }
        JAGE_CHECK(gpu.renderer->render_to_float(world, st, out, err));
    };
    auto settle = [&](const rn::RenderSettings& st, std::vector<float>& out) { for (int f = 0; f < 16; ++f) frame(st, out); };
    auto follows = [&](const char* what, const rn::RenderSettings& before, const rn::RenderSettings& after, const auto& change) {
        std::vector<float> held, held_next, moved, fresh;
        gpu.renderer->reset_history();
        settle(before, held);
        frame(before, held_next);
        change();
        world.advance_tick();
        settle(after, moved);
        gpu.renderer->reset_history();
        settle(after, fresh);
        const std::size_t stale = pixels_apart(held, fresh, 0.1f), behind = pixels_apart(moved, fresh, 0.1f);
        std::printf("    %s: held %d, changed px=%zu, behind px=%zu, largest behind %.4f\n", what, held_next == held ? 1 : 0, stale, behind, static_cast<double>(largest_apart(moved, fresh)));
        JAGE_CHECK(held_next == held);
        JAGE_CHECK(stale >= 20u);
        JAGE_CHECK(behind * 10u <= stale);
    };

    follows("caster moves 5 cm", base, base, [&] { world.get<jage::scene::Transform>(scene.caster)->position.x += 0.05f; });
    follows("sun turns 10 degrees", base, base, [&] { world.get<jage::scene::Transform>(scene.sun)->rotation = rn::quat_from_euler_degrees(-24.0f, -58.0f, 0.0f); });

    rn::RenderSettings shorter = base;
    shorter.contact_shadow_length = 0.08f;
    follows("length 0.25 to 0.08 m", base, shorter, [] {});
    rn::RenderSettings thinner = base;
    thinner.contact_shadow_thickness = 0.01f;
    follows("thickness 0.04 to 0.01 m", base, thinner, [] {});
    rn::RenderSettings medium = base;
    medium.contact_shadows = rn::ContactShadowsTier::Medium;
    follows("tier high to medium steps", base, medium, [] {});

    script_draw = true;
    follows("script draw moves 5 cm", base, base, [&] { drawn_x += 0.05f; });
    script_draw = false;

    jage::assets::MeshBlob blob;
    jage::assets::LodLevel lod;
    lod.mesh = rn::make_cube(1.0f);
    lod.mesh.joints.assign(lod.mesh.positions.size() * 4, 0);
    lod.mesh.weights.assign(lod.mesh.positions.size() * 4, 0.0f);
    for (std::size_t v = 0; v < lod.mesh.positions.size(); ++v) lod.mesh.weights[v * 4] = 1.0f;
    blob.lods.push_back(std::move(lod));
    const jage::assets::Mat4 inverse_bind[1] = {};
    JAGE_CHECK(gpu.renderer->bind_skin(cube_mesh, blob, inverse_bind));
    JAGE_CHECK(world.add(scene.caster, jage::ecs::type_id<rn::SkinnedMesh>()));
    gpu.renderer->set_pose_source([&pose_x](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) {
        if (bones.empty()) return false;
        bones[0] = rn::Mat4::translation(pose_x, 0.0f, 0.0f);
        return true;
    });
    world.advance_tick();
    follows("skinned pose moves 5 cm", base, base, [&] { pose_x = 0.05f / 0.06f; });
}

// A change that leaves the contact shadow as it was ends in the hold a fresh history makes, whatever frame it came on.
JAGE_TEST(contactshadows, the_hold_after_a_change_is_the_fresh_hold_whenever_the_change_came) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    std::string err;
    jage::ecs::World cube_world;
    rn::ContactShadowScene cube_scene;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, cube_world, rn::ContactShadowSceneKind::Contact, cube_scene, err));
    const rn::MeshRenderer* caster_mr = cube_world.get<rn::MeshRenderer>(cube_scene.caster);
    JAGE_CHECK(caster_mr != nullptr);
    if (caster_mr == nullptr) return;
    const std::uint64_t cube_mesh = caster_mr->mesh.id, cube_material = caster_mr->material.id;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.debug_view = 21;
    // the main light's sum in the contact scene, the local lights' sums beside it in the local-lights scene
    for (const rn::ContactShadowSceneKind kind : {rn::ContactShadowSceneKind::Contact, rn::ContactShadowSceneKind::LocalLights}) {
        jage::ecs::World world;
        rn::ContactShadowScene scene;
        JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, kind, scene, err));
        auto held_after_change_at = [&](int still_before, std::vector<float>& held) {
            std::vector<float> out;
            gpu.renderer->reset_history();
            for (int f = 0; f < still_before; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, out, err));
            rn::DrawParams p;
            p.mesh = cube_mesh; p.material = cube_material;
            gpu.renderer->draw_mesh(p, box_world(0.0f, 0.04f, 500.0f, 0.06f, 0.08f, 0.06f));
            JAGE_CHECK(gpu.renderer->render_to_float(world, s, out, err));
            for (int f = 0; f < 18; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, held, err));
            JAGE_CHECK(gpu.renderer->render_to_float(world, s, out, err));
            JAGE_CHECK(out == held);
        };
        std::vector<float> fresh, fresh_next, early, late;
        gpu.renderer->reset_history();
        for (int f = 0; f < 16; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, fresh, err));
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, fresh_next, err));
        JAGE_CHECK(fresh_next == fresh);
        std::size_t local_shadowed = 0;
        for (std::size_t i = 0; i < fresh.size(); i += 4) local_shadowed += fresh[i + 1] < 0.9f ? 1u : 0u;
        held_after_change_at(3, early);
        held_after_change_at(8, late);
        std::printf("    %s: hold after a change: early to fresh %zu px (largest %.6f), late to fresh %zu px (largest %.6f), %zu px green below 0.9\n",
                    std::string(rn::contact_shadow_scene_kind_name(kind)).c_str(), pixels_apart(early, fresh, 0.0f), static_cast<double>(largest_apart(early, fresh)),
                    pixels_apart(late, fresh, 0.0f), static_cast<double>(largest_apart(late, fresh)), local_shadowed);
        if (kind == rn::ContactShadowSceneKind::LocalLights) JAGE_CHECK(local_shadowed > 0);
        JAGE_CHECK(early == fresh);
        JAGE_CHECK(late == fresh);
    }
}

// The still sums render wherever the histories do: the main sum in OpenGL ES 3.0's core targets, so no float target extension is asked for.
JAGE_TEST(contactshadows, the_still_sums_render_wherever_the_histories_do) {
    const std::uint32_t target = r::TextureUsage::RenderTarget;
    JAGE_CHECK(rn::kContactShadowStillFormat == r::Format::RG8Unorm);
    JAGE_CHECK(r::within_target_limits(r::TargetLimits::Gles30, rn::kContactShadowStillFormat, target));
    JAGE_CHECK(!r::within_target_limits(r::TargetLimits::Gles30, r::Format::R32Float, target));
    JAGE_CHECK(r::within_target_limits(r::TargetLimits::VulkanCore, rn::kContactShadowStillFormat, target));
    // the local sums share the main history's half-float class, which every contact-shadow device renders
    JAGE_CHECK(rn::kContactShadowLocalStillFormat == r::Format::RGBA16Float);
    JAGE_CHECK(r::within_target_limits(r::TargetLimits::VulkanCore, rn::kContactShadowLocalStillFormat, target));
    ContactGpu gpu;
    if (!gpu.ok) return;
    const std::uint32_t usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    JAGE_CHECK(gpu.device->supports_format(rn::kContactShadowStillFormat, usage));
    JAGE_CHECK(gpu.device->supports_format(rn::kContactShadowLocalStillFormat, usage));
}

// The first still frames after a stop and after an unseen one-frame change show no more hatching than the moving image or the hold.
JAGE_TEST(contactshadows, the_first_still_frames_after_a_stop_or_an_unseen_change_are_no_noisier_than_before) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    jage::ecs::World world;
    rn::ContactShadowScene scene;
    std::string err;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, rn::ContactShadowSceneKind::Contact, scene, err));
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 640; s.height = 360; s.msaa = 1; s.post = false;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.debug_view = 21;
    const rn::MeshRenderer* caster_mr = world.get<rn::MeshRenderer>(scene.caster);
    JAGE_CHECK(caster_mr != nullptr);
    const std::uint64_t cube_mesh = caster_mr->mesh.id, cube_material = caster_mr->material.id;
    std::vector<float> hold, img;
    rn::place_contact_shadow_camera(world, scene, 0.0f);
    gpu.renderer->reset_history();
    for (int f = 0; f < 17; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, hold, err));
    auto noise = [&](const std::vector<float>& image) {
        std::size_t count = 0, noisy = 0;
        double dev = 0.0;
        wedge_noise(image, hold, s.width, count, noisy, dev);
        JAGE_CHECK(count >= 100);
        return dev;
    };
    const double hold_dev = noise(hold);
    gpu.renderer->reset_history();
    for (int f = 0; f < 12; ++f) {
        rn::place_contact_shadow_camera(world, scene, static_cast<float>(11 - f) * 0.004f);
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, img, err));
    }
    const double moving_dev = noise(img);
    double stop_dev[4] = {};
    for (double& d : stop_dev) {
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, img, err));
        d = noise(img);
    }
    for (int f = 0; f < 16; ++f) JAGE_CHECK(gpu.renderer->render_to_float(world, s, img, err));
    JAGE_CHECK(img == hold);
    rn::DrawParams p;
    p.mesh = cube_mesh; p.material = cube_material;
    gpu.renderer->draw_mesh(p, box_world(0.0f, 0.04f, 500.0f, 0.06f, 0.08f, 0.06f));
    JAGE_CHECK(gpu.renderer->render_to_float(world, s, img, err));
    const double changed_dev = noise(img);
    double unseen_dev[4] = {};
    for (double& d : unseen_dev) {
        JAGE_CHECK(gpu.renderer->render_to_float(world, s, img, err));
        d = noise(img);
    }
    std::printf("    hatching: hold %.4f, moving %.4f, after the stop %.4f %.4f %.4f %.4f, unseen change %.4f, after it %.4f %.4f %.4f %.4f\n", hold_dev, moving_dev,
                stop_dev[0], stop_dev[1], stop_dev[2], stop_dev[3], changed_dev, unseen_dev[0], unseen_dev[1], unseen_dev[2], unseen_dev[3]);
    for (const double d : stop_dev) JAGE_CHECK(d <= std::max(moving_dev, hold_dev) * 1.1);
    for (const double d : unseen_dev) JAGE_CHECK(d <= std::max(changed_dev, hold_dev) * 1.1);
}

#if JAGE_PRIVATE_TESTS
// Single-sample solid-sky scenes alias prepass-normals and scene-color; first frames on a fresh Renderer must keep every sky tile and shadow intact.
JAGE_TEST(contactshadows, aliased_prepass_and_solid_sky_forward_keep_sky_and_shadows_on_fresh_renderer) {
    jage::jobs::ScopedStart pool;
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> device = r::create_device(dd);
    if (!device || device->capabilities().backend == r::Backend::Null) return;
    r::Device& dev = *device;
    std::string err;
    auto render_sea = [&](bool shadows) {
        rn::Renderer renderer(dev);
        JAGE_CHECK(renderer.init(err));
        jage::ecs::World world;
        rn::SeaPortScene scene;
        JAGE_CHECK(rn::build_sea_port_scene(renderer, world, scene, err, true));
        rn::set_sea_port_globals(renderer, 1.0f);
        rn::RenderSettings settings = rn::sea_port_scene_settings();
        settings.shadows = shadows;
        std::vector<std::uint8_t> frame0, frame1;
        JAGE_CHECK(renderer.render_to_image(world, settings, frame0, err));
        JAGE_CHECK(renderer.render_to_image(world, settings, frame1, err));
        return std::pair{std::move(frame0), std::move(frame1)};
    };
    const auto [lit0, lit1] = render_sea(false);
    const auto [shaded0, shaded1] = render_sea(true);
    auto check_pair = [&](const char* label, const std::vector<std::uint8_t>& lit, const std::vector<std::uint8_t>& shaded) {
        const std::size_t expected = 320u * 200u * 4u;
        JAGE_CHECK(lit.size() == expected && shaded.size() == expected);
        if (lit.size() != expected || shaded.size() != expected) return;
        std::size_t sky_dark = 0, darker = 0, brighter = 0;
        double ratio = 0.0;
        for (std::uint32_t y = 0; y < 28; ++y) {
            for (std::uint32_t x = 0; x < 320; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * 320u + x) * 4u;
                if (shaded[i] < 120 || shaded[i + 1] < 145 || shaded[i + 2] < 170) ++sky_dark;
            }
        }
        for (std::size_t i = 0; i + 3 < lit.size(); i += 4) {
            const double a = 0.2126 * lit[i] + 0.7152 * lit[i + 1] + 0.0722 * lit[i + 2];
            const double b = 0.2126 * shaded[i] + 0.7152 * shaded[i + 1] + 0.0722 * shaded[i + 2];
            if (b < a - 4.0) { ++darker; ratio += b / a; }
            if (b > a + 2.0) ++brighter;
        }
        const double mean = darker > 0 ? ratio / static_cast<double>(darker) : 0.0;
        std::printf("    %s: sky_dark=%zu, darker=%zu, ratio=%.3f, brighter=%zu\n", label, sky_dark, darker, mean, brighter);
        JAGE_CHECK(sky_dark == 0);
        JAGE_CHECK(darker > 150 && brighter < 20 && mean > 0.6 && mean < 0.95);
    };
    check_pair("frame 0", lit0, shaded0);
    check_pair("frame 1", lit1, shaded1);
}
#endif

// Two moving runs whose caster arrives on different frames show the same contact shadow bits once the moving blend has settled.
JAGE_TEST(contactshadows, the_moving_blend_settles_on_the_same_bits_whenever_a_caster_arrived) {
    ContactGpu gpu;
    if (!gpu.ok) return;
    std::string err;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1; s.post = false;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.debug_view = 21;
    jage::ecs::World cube_world;
    rn::ContactShadowScene cube_scene;
    JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, cube_world, rn::ContactShadowSceneKind::Contact, cube_scene, err));
    const rn::MeshRenderer* caster_mr = cube_world.get<rn::MeshRenderer>(cube_scene.caster);
    JAGE_CHECK(caster_mr != nullptr);
    if (caster_mr == nullptr) return;
    rn::DrawParams p;
    p.mesh = caster_mr->mesh.id; p.material = caster_mr->material.id;
    for (const rn::ContactShadowSceneKind kind : {rn::ContactShadowSceneKind::Contact, rn::ContactShadowSceneKind::LocalLights}) {
        jage::ecs::World world;
        rn::ContactShadowScene scene;
        JAGE_CHECK(rn::build_contact_shadow_scene(*gpu.renderer, world, kind, scene, err));
        const float caster_x = kind == rn::ContactShadowSceneKind::Contact ? 0.12f : -0.10f;
        auto moving_after = [&](int arrives, std::vector<float>& out) {
            gpu.renderer->reset_history();
            for (int f = 0; f < 160; ++f) {
                // an unseen draw that moves every frame keeps the camera in the moving blend
                gpu.renderer->draw_mesh(p, box_world(500.0f + 0.01f * static_cast<float>(f), 0.04f, 500.0f, 0.06f, 0.08f, 0.06f));
                if (f >= arrives) gpu.renderer->draw_mesh(p, box_world(caster_x, 0.03f, 0.14f, 0.55f, 0.06f, 0.08f));
                JAGE_CHECK(gpu.renderer->render_to_float(world, s, out, err));
            }
        };
        auto apart = [](const std::vector<float>& a, const std::vector<float>& b, float tol, float& largest) {
            std::size_t n = 0;
            largest = 0.0f;
            for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
                float d = 0.0f;
                for (std::size_t c = 0; c < 3; ++c) d = std::max(d, std::fabs(a[i + c] - b[i + c]));
                largest = std::max(largest, d);
                if (d > tol) ++n;
            }
            return n;
        };
        std::vector<float> early, late, never;
        moving_after(0, early);
        moving_after(40, late);
        moving_after(1000, never);
        float largest = 0.0f, unused = 0.0f;
        const std::size_t differ = apart(early, late, 0.0f, largest);
        const std::size_t covered = apart(early, never, 0.01f, unused);
        std::printf("    %s: settled moving blend, caster from frame 0 against frame 40: %zu px apart (largest %.6f), %zu px its shadow covers\n",
                    std::string(rn::contact_shadow_scene_kind_name(kind)).c_str(), differ, static_cast<double>(largest), covered);
        JAGE_CHECK(covered > 0u);
        JAGE_CHECK(early == late);
    }
}
