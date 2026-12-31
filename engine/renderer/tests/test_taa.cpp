#include "jage/renderer/impostor_scene.hpp"
#include "jage/renderer/hlod_scene.hpp"
// The temporal method's jitter, raster projection and motion contract (manual 15, "Temporal anti-aliasing").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/components.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/tolerance.hpp"
#include "graph_fixtures.hpp"
#include "refusal.hpp"
#include "velocity_reader.hpp"
#if JAGE_PRIVATE_TESTS
#include "private_scenes.hpp"
#endif

namespace rn = jage::renderer;
namespace ecs = jage::ecs;

namespace {

struct Gpu {
    std::unique_ptr<jage::rhi::Device> dev;
    bool start() {
        dev = jage::test::try_create_native_device("taa-tests", true);
        if (!jage::test::require_graphics_device(dev, "temporal anti-aliasing")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        return true;
    }
    ~Gpu() { if (jage::jobs::started()) jage::jobs::stop(); }
};

// Lit boxes on a plane under one sun without shadows, a solid clear: no LOD fade, no dithering, the same lights in every cluster.
struct PlainScene {
    std::unique_ptr<rn::Renderer> r;
    ecs::World world;
    ecs::Entity camera, sun;
    bool build(jage::rhi::Device& dev, std::string& error, float smoothness = rn::kDefaultSmoothness) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        r = std::make_unique<rn::Renderer>(dev);
        if (!r->init(error)) return false;
        r->bind_mesh(0x7AA0001, r->meshes().add_primitive("taa/cube", rn::make_cube(1)));
        r->bind_mesh(0x7AA0002, r->meshes().add_primitive("taa/ground", rn::make_plane(40, 4)));
        rn::GpuMaterial grey, red;
        grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
        red.base_color[0] = 0.8f; red.base_color[1] = 0.2f; red.base_color[2] = 0.1f;
        grey.smoothness = red.smoothness = smoothness;
        r->bind_material(0x7AA0011, r->materials().add("taa/grey", grey, "Lit", false, false));
        r->bind_material(0x7AA0012, r->materials().add("taa/red", red, "Lit", false, false));
        camera = fill(world, sun);
        return true;
    }
    // the scene's entities into a world; the camera comes back
    static ecs::Entity fill(ecs::World& world, ecs::Entity& sun) {
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t mesh, std::uint64_t material, jage::schema::Vec3 at, jage::schema::Quat rot) {
            const ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            world.get<jage::scene::Transform>(e)->rotation = rot;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = material;
        };
        add(0x7AA0002, 0x7AA0011, {0, 0, 0}, {});
        for (int k = 0; k < 5; ++k) add(0x7AA0001, 0x7AA0012, {-3.0f + 1.5f * static_cast<float>(k), 0.5f, -1.0f - 0.7f * static_cast<float>(k)}, rn::quat_from_euler_degrees(0, 17.0f * static_cast<float>(k), 0));
        const ecs::TypeId light_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        sun = world.create(light_types);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        const ecs::Entity camera = world.create(camera_types);
        world.get<jage::scene::Transform>(camera)->position = {0, 2, 6};
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-15, 0, 0);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 50; c->msaa = 4; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0.2f, 0.3f, 0.4f, 1};
        world.advance_tick();
        return camera;
    }
};

rn::RenderSettings plain_settings() {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 160; s.height = 90; s.msaa = 1; s.post = false; s.shadows = false;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    // the resolve's own frame: the sharpening has its cases
    s.aa_sharpness = 0;
    return s;
}

// Pixels of `b` shifted by (dx, dy) against `a` more than one level apart in a channel, inside a border of two pixels.
std::size_t shifted_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint32_t w, std::uint32_t h, int dx, int dy, int& largest) {
    std::size_t n = 0;
    largest = 0;
    for (std::uint32_t y = 2; y + 2 < h; ++y)
        for (std::uint32_t x = 2; x + 2 < w; ++x) {
            const std::size_t ia = (static_cast<std::size_t>(y) * w + x) * 4;
            const std::size_t ib = (static_cast<std::size_t>(static_cast<int>(y) + dy) * w + static_cast<std::size_t>(static_cast<int>(x) + dx)) * 4;
            int d = 0;
            for (int c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(a[ia + static_cast<std::size_t>(c)]) - static_cast<int>(b[ib + static_cast<std::size_t>(c)])));
            largest = std::max(largest, d);
            if (d > 1) ++n;
        }
    return n;
}

}  // namespace

// The offsets of the sequence and the fade phases are pinned by one hash, the same on every machine; the last of eight is the page's
// example (-0.4375, 0.389), and a frame thrice the render size takes the cap of 64 phases.
JAGE_TEST(taa, the_jitter_sequence_lies_within_one_ulp_of_its_reference) {
    std::vector<float> values;
    const rn::FrameSizes same{320, 180, 320, 180}, upscaled{320, 180, 960, 540};
    for (std::uint32_t f = 0; f < 64; ++f) {
        for (const rn::FrameSizes& sizes : {same, upscaled}) {
            const rn::Jitter j = rn::temporal_jitter(f, sizes);
            values.insert(values.end(), {j.pixels[0], j.pixels[1], j.ndc[0], j.ndc[1], static_cast<float>(j.phase), static_cast<float>(j.phases), rn::temporal_fade_phase(j)});
        }
    }
    const rn::Jitter last = rn::temporal_jitter(63, same);
    JAGE_CHECK(last.phases == 8 && last.phase == 7 && last.pixels[0] == -0.4375f && std::fabs(last.pixels[1] - 0.388888896f) < 1e-7f);
    JAGE_CHECK(rn::temporal_jitter(0, upscaled).phases == 64 && rn::temporal_jitter(8, same).pixels[0] == rn::temporal_jitter(0, same).pixels[0]);
    // the fade phases of eight frames are the eight eighths' centres, each once
    std::vector<float> fades;
    for (std::uint32_t f = 0; f < 8; ++f) fades.push_back(rn::temporal_fade_phase(rn::temporal_jitter(f, same)));
    std::sort(fades.begin(), fades.end());
    for (std::uint32_t k = 0; k < 8; ++k) JAGE_CHECK(fades[k] == (static_cast<float>(k) + 0.5f) / 8.0f);
    JAGE_CHECK(jage::test::check_within_reference(std::string(JAGE_RENDERER_REFS) + "/taa_jitter.f32", values, jage::test::Tolerance{0, 0, 1}));
}

// A reference offset of one pixel moves the image one pixel right or down (the sign and unit of Jitter.pixels), and a fresh temporal
// renderer's first frame is the frame under temporal_jitter(0)'s offset but for its edges, which it smooths.
JAGE_TEST(taa, a_fixed_offset_moves_the_image_by_its_pixels) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene a, b;
    std::string error;
    // smooth enough that the sun's highlight draws a gradient over the ground
    JAGE_CHECK(a.build(*g.dev, error, 0.5f) && b.build(*g.dev, error, 0.5f));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const rn::RenderSettings s = plain_settings();
    std::vector<std::uint8_t> still, right, down, at_zero, first;
    JAGE_CHECK(a.r->render_to_image(a.world, s, still, error));
    rn::RenderSettings shifted = s;
    shifted.reference_offset = true;
    shifted.reference_offset_pixels[0] = 1;
    JAGE_CHECK(a.r->render_to_image(a.world, shifted, right, error));
    shifted.reference_offset_pixels[0] = 0;
    shifted.reference_offset_pixels[1] = 1;
    JAGE_CHECK(a.r->render_to_image(a.world, shifted, down, error));
    int largest_right = 0, largest_down = 0, largest_first = 0;
    const std::size_t apart_right = shifted_apart(still, right, s.width, s.height, 1, 0, largest_right);
    const std::size_t apart_down = shifted_apart(still, down, s.width, s.height, 0, 1, largest_down);
    const rn::Jitter j0 = rn::temporal_jitter(0, rn::FrameSizes{s.width, s.height, s.width, s.height});
    shifted.reference_offset_pixels[0] = j0.pixels[0];
    shifted.reference_offset_pixels[1] = j0.pixels[1];
    JAGE_CHECK(a.r->render_to_image(a.world, shifted, at_zero, error));
    rn::RenderSettings temporal = s;
    temporal.aa_method = rn::AaMethod::Temporal;
    temporal.msaa = 4;  // the method draws its screen cameras at one sample whatever the key asks
    JAGE_CHECK(b.r->render_to_image(b.world, temporal, first, error));
    JAGE_CHECK(b.r->frame_jitter().phases == 8 && b.r->frame_jitter().phase == 0);
    // a pixel whose eight neighbours lie within a level of it has no edge
    std::size_t apart_first = 0, flat = 0, smoothed = 0;
    for (std::uint32_t y = 1; y + 1 < s.height; ++y) for (std::uint32_t x = 1; x + 1 < s.width; ++x) {
        const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4;
        int step = 0, apart = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const std::size_t k = (static_cast<std::size_t>(static_cast<int>(y) + dy) * s.width + static_cast<std::size_t>(static_cast<int>(x) + dx)) * 4 + c;
                step = std::max(step, std::abs(int{at_zero[k]} - int{at_zero[i + c]}));
            }
            apart = std::max(apart, std::abs(int{at_zero[i + c]} - int{first[i + c]}));
        }
        if (step <= 1) { ++flat; largest_first = std::max(largest_first, apart); apart_first += apart > 1 ? 1u : 0u; }
        else if (apart > 1) ++smoothed;
    }
    std::printf("    offset (1, 0): %zu pixels over a level, largest %d; (0, 1): %zu, largest %d; first temporal frame against (%.4f, %.4f): %zu of %zu pixels without an edge, largest %d, %zu edge pixels smoothed\n", apart_right, largest_right,
                apart_down, largest_down, static_cast<double>(j0.pixels[0]), static_cast<double>(j0.pixels[1]), apart_first, flat, largest_first, smoothed);
    JAGE_CHECK(apart_right == 0 && apart_down == 0 && apart_first == 0 && flat > 1000 && smoothed > 20);
    std::set<std::uint32_t> colours;
    for (std::size_t i = 0; i + 3 < still.size(); i += 4) { std::uint32_t c = 0; std::memcpy(&c, &still[i], 4); colours.insert(c); }
    std::printf("    %zu colours in the frame\n", colours.size());
    JAGE_CHECK(colours.size() > 30);
    JAGE_CHECK(still != right && still != down);
}

// Over eight phases the camera's lists, the cluster lists, the shadow views and the Camera component stay what the first phase made.
JAGE_TEST(taa, jitter_reaches_no_list_cluster_shadow_view_or_component) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
    rn::RenderSettings s = rn::test_scene_settings();
    s.aa_method = rn::AaMethod::Temporal;
    const rn::Camera camera_before = *world.get<rn::Camera>(ts.camera);
    std::vector<std::array<std::uint32_t, 2>> visible0;
    std::vector<std::uint32_t> clusters0;
    std::vector<float> shadows0;
    std::vector<std::uint8_t> img;
    float jitter0[2] = {0, 0};
    std::size_t lists_apart = 0, clusters_apart = 0, shadows_apart = 0, jitters = 0;
    // the first frame enters every renderer into the store; the lists of a still camera from the second frame on
    JAGE_CHECK(r.render_to_image(world, s, img, error));
    for (std::uint32_t f = 1; f < 9; ++f) {
        JAGE_CHECK(r.render_to_image(world, s, img, error));
        std::vector<std::uint32_t> clusters;
        JAGE_CHECK(r.read_clusters(clusters));
        std::vector<float> shadows;
        for (const rn::ShadowView& v : r.shadow_views()) shadows.insert(shadows.end(), v.view_projection.m, v.view_projection.m + 16);
        const rn::Jitter& j = r.frame_jitter();
        JAGE_CHECK(j.phase == f % 8 && j.phases == 8);
        if (f == 1) { visible0 = r.visible(); clusters0 = clusters; shadows0 = shadows; jitter0[0] = j.pixels[0]; jitter0[1] = j.pixels[1]; continue; }
        if (r.visible() != visible0) ++lists_apart;
        if (clusters != clusters0) ++clusters_apart;
        if (shadows != shadows0) ++shadows_apart;
        if (j.pixels[0] != jitter0[0] || j.pixels[1] != jitter0[1]) ++jitters;
    }
    const rn::Camera camera_after = *world.get<rn::Camera>(ts.camera);
    std::printf("    7 phases after the first: %zu with other lists, %zu with other cluster lists, %zu with other shadow views, %zu with another offset; %zu entries, %zu cluster words, %zu shadow views\n",
                lists_apart, clusters_apart, shadows_apart, jitters, visible0.size(), clusters0.size(), shadows0.size() / 16);
    JAGE_CHECK(lists_apart == 0 && clusters_apart == 0 && shadows_apart == 0 && jitters == 7);
    JAGE_CHECK(!visible0.empty() && !clusters0.empty() && !shadows0.empty());
    JAGE_CHECK(camera_before.fov == camera_after.fov && camera_before.near_plane == camera_after.near_plane && camera_before.far_plane == camera_after.far_plane &&
               camera_before.msaa == camera_after.msaa && std::memcmp(&camera_before.viewport, &camera_after.viewport, sizeof camera_before.viewport) == 0);
}

// A still camera under jitter writes zero motion: motion_out takes the jitter out in every forward family the scenes draw, and debug view
// 23 shows it mid grey.
JAGE_TEST(taa, a_still_scene_under_jitter_has_zero_motion) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    struct Case { const char* name; int kind; };
    const Case cases[] = {{"test scene", 0}, {"material layers scene", 1}};
    for (const Case& c : cases) {
        rn::Renderer r(*g.dev);
        std::string error;
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::RenderSettings s;
        if (c.kind == 0) { rn::TestScene ts; JAGE_CHECK(rn::build_test_scene(r, world, ts, error)); s = rn::test_scene_settings(); }
        if (c.kind == 1) { rn::UrpShaderScene us; JAGE_CHECK(rn::build_urp_shader_scene(r, world, us, error)); s = rn::urp_shader_scene_settings(); }
        if (!error.empty()) { std::printf("    %s: %s\n", c.name, error.c_str()); continue; }
        s.aa_method = rn::AaMethod::Temporal;
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        rn::test::VelocityReader* velocity = reader.get();
        r.add_feature(std::move(reader));
        std::vector<std::uint8_t> img;
        float largest = 0;
        for (std::uint32_t f = 0; f < 8; ++f) {
            JAGE_CHECK(r.render_to_image(world, s, img, error));
            JAGE_CHECK(velocity->saw_velocity && (r.frame_jitter().pixels[0] != 0 || r.frame_jitter().pixels[1] != 0));
            for (const float v : velocity->pixels()) largest = std::max(largest, std::fabs(v));
        }
        rn::RenderSettings view = s;
        view.debug_view = rn::kMotionDebugView;
        std::vector<float> shown;
        JAGE_CHECK(r.render_to_float(world, view, shown, error));
        float off_grey = 0;
        for (std::size_t i = 0; i + 3 < shown.size(); i += 4)
            for (std::size_t k = 0; k < 3; ++k) off_grey = std::max(off_grey, std::fabs(shown[i + k] - 0.5f));
        std::printf("    %s: the largest motion over eight phases %.5f pixels; debug view 23 at most %.5f off mid grey\n", c.name, static_cast<double>(largest), static_cast<double>(off_grey));
        JAGE_CHECK(largest < 0.01f);
        JAGE_CHECK(!shown.empty() && off_grey < 0.002f);
    }
}

namespace {

// PlainScene with a box that moves, a skinned box whose pose moves, the ambient occlusion and contact shadows: every history a frame advances.
struct MotionScene : PlainScene {
    ecs::Entity mover, skinned;
    float pose_x = 0;
    bool build_motion(jage::rhi::Device& dev, std::string& error) {
        if (!build(dev, error)) return false;
        r->add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
        r->bind_mesh(0x7AA0003, r->meshes().add_primitive("taa/skinned-cube", rn::make_cube(1)));
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel lod;
        lod.mesh = rn::make_cube(1.0f);
        lod.mesh.joints.assign(lod.mesh.positions.size() * 4, 0);
        lod.mesh.weights.assign(lod.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < lod.mesh.positions.size(); ++v) lod.mesh.weights[v * 4] = 1.0f;
        blob.lods.push_back(std::move(lod));
        const jage::assets::Mat4 inverse_bind[1] = {};
        if (!r->bind_skin(0x7AA0003, blob, inverse_bind)) { error = "bind_skin refused the skinned box"; return false; }
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        mover = world.create(types);
        world.get<jage::scene::Transform>(mover)->position = {1.5f, 0.5f, 1.5f};
        world.get<rn::MeshRenderer>(mover)->mesh.id = 0x7AA0001;
        world.get<rn::MeshRenderer>(mover)->material.id = 0x7AA0012;
        skinned = world.create(types);
        world.get<jage::scene::Transform>(skinned)->position = {-1.5f, 0.5f, 1.5f};
        world.get<rn::MeshRenderer>(skinned)->mesh.id = 0x7AA0003;
        world.get<rn::MeshRenderer>(skinned)->material.id = 0x7AA0011;
        if (!world.add(skinned, ecs::type_id<rn::SkinnedMesh>())) { error = "no SkinnedMesh"; return false; }
        r->set_pose_source([this](const ecs::World&, ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) {
            if (bones.empty()) return false;
            bones[0] = rn::Mat4::translation(pose_x, 0.0f, 0.0f);
            return true;
        });
        world.advance_tick();
        return true;
    }
    void step(float x) {
        world.get<jage::scene::Transform>(mover)->position.x = 1.5f + x;
        pose_x = x;
        world.advance_tick();
    }
};

float largest_motion(const std::vector<float>& v) {
    float m = 0;
    for (const float x : v) m = std::max(m, std::fabs(x));
    return m;
}

}  // namespace

// A reference-offset frame reads the histories and advances none: with moving boxes (one skinned), sun shadows, AO and contact shadows,
// one at no offset draws the frame before it again, and the frame after two of them is byte for byte that of a run without them.
JAGE_TEST(taa, a_reference_offset_frame_advances_no_history) {
    Gpu g;
    if (!g.start()) return;
    MotionScene a, b;
    std::string error;
    JAGE_CHECK(a.build_motion(*g.dev, error) && b.build_motion(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    for (MotionScene* m : {&a, &b}) { m->world.get<rn::Light>(m->sun)->shadows = true; m->world.advance_tick(); }
    rn::RenderSettings s = plain_settings();
    s.shadows = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    auto reader_a = std::make_unique<rn::test::VelocityReader>(*g.dev), reader_b = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* va = reader_a.get();
    rn::test::VelocityReader* vb = reader_b.get();
    a.r->add_feature(std::move(reader_a));
    b.r->add_feature(std::move(reader_b));
    std::vector<std::uint8_t> ia, ib;
    for (MotionScene* m : {&a, &b}) {
        m->step(0);
        JAGE_CHECK(m->r->render_to_image(m->world, s, ia, error));
        m->step(0.1f);
        JAGE_CHECK(m->r->render_to_image(m->world, s, ia, error));
    }
    const std::vector<float> first = va->pixels();
    const float moving = largest_motion(first);
    float vertical = 0;  // both boxes move along x alone
    for (std::size_t i = 1; i < first.size(); i += 2) vertical = std::max(vertical, std::fabs(first[i]));
    const std::vector<std::uint8_t> before = ia;
    const rn::RenderStats& st = a.r->stats();
    JAGE_CHECK(st.contact_shadows != rn::ContactShadowsTier::Off && st.ambient_occlusion != rn::AmbientOcclusionForm::Off && st.shadow_views > 0);
    rn::RenderSettings ref = s;
    ref.reference_offset = true;
    float in_reference[2] = {0, 0};
    int again_largest = 0;
    const float offsets[2][2] = {{0.0f, 0.0f}, {-0.4f, 0.1f}};
    for (int k = 0; k < 2; ++k) {
        ref.reference_offset_pixels[0] = offsets[k][0];
        ref.reference_offset_pixels[1] = offsets[k][1];
        JAGE_CHECK(a.r->render_to_image(a.world, ref, ia, error));
        in_reference[k] = largest_motion(va->pixels());
        if (k == 0) for (std::size_t i = 0; i < ia.size() && i < before.size(); ++i) again_largest = std::max(again_largest, std::abs(static_cast<int>(ia[i]) - static_cast<int>(before[i])));
    }
    a.step(0.2f);
    b.step(0.2f);
    JAGE_CHECK(a.r->render_to_image(a.world, s, ia, error));
    JAGE_CHECK(b.r->render_to_image(b.world, s, ib, error));
    const std::vector<float> after_a = va->pixels(), after_b = vb->pixels();
    std::size_t apart = 0;
    for (std::size_t i = 0; i < ia.size() && i < ib.size(); ++i) if (ia[i] != ib[i]) ++apart;
    std::printf("    largest motion %.3f pixels in the frame (vertical %.5f), %.3f and %.3f in the two reference frames; the one at no offset at most %d levels from the frame; the next frame %zu bytes apart from the run without them, motion targets equal %d\n",
                static_cast<double>(moving), static_cast<double>(vertical), static_cast<double>(in_reference[0]), static_cast<double>(in_reference[1]), again_largest, apart, after_a == after_b ? 1 : 0);
    JAGE_CHECK(moving > 0.5f && vertical < 0.01f && again_largest <= 1);
    JAGE_CHECK(std::fabs(in_reference[0] - moving) < 0.02f && std::fabs(in_reference[1] - moving) < 0.02f);
    JAGE_CHECK(apart == 0 && after_a == after_b);
    // the offset the last reference frame had stands in no matrix of the frame after it
    JAGE_CHECK(std::memcmp(a.r->prev_raster_view_projection().m, b.r->prev_raster_view_projection().m, sizeof b.r->prev_raster_view_projection().m) == 0);
}

// A still camera under jitter writes zero motion at the forward families the first scenes leave out: the impostors, the far-field
// proxies, the ground splat, a shader graph's forward entry and the skinned velocity pass.
JAGE_TEST(taa, the_impostor_hlod_splat_graph_and_skinned_sites_write_zero_motion_under_jitter) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    struct Case { const char* name; int kind; };
    const Case cases[] = {{"impostor scene", 0}, {"far-field proxy scene", 1}, {"shader graph scene", 3}, {"skinned box", 4},
#if JAGE_PRIVATE_TESTS
                          {"ground splat scene", 2},
#endif
    };
    for (const Case& c : cases) {
        std::unique_ptr<rn::Renderer> own;
        MotionScene ms;
        ecs::World world;
        rn::RenderSettings s;
        std::string error;
        rn::Renderer* r = nullptr;
        ecs::World* w = &world;
        if (c.kind == 4) {
            JAGE_CHECK(ms.build_motion(*g.dev, error));
            r = ms.r.get(); w = &ms.world; s = plain_settings();
        } else {
            own = std::make_unique<rn::Renderer>(*g.dev);
            r = own.get();
            JAGE_CHECK(r->init(error));
            if (c.kind == 0) { s = rn::impostor_scene_settings(); rn::ImpostorScene is; JAGE_CHECK(rn::build_impostor_scene(*r, world, is, error, s)); }
            if (c.kind == 1) { s = rn::test_scene_settings(); rn::HlodSceneSpec spec; spec.instances = 2000; spec.extent = 1024; rn::HlodScene hs; JAGE_CHECK(rn::build_hlod_scene(*r, world, spec, s, hs, error)); }
#if JAGE_PRIVATE_TESTS
            if (c.kind == 2) { s = rn::sea_port_scene_settings(); rn::SeaPortScene sp; JAGE_CHECK(rn::build_ground_splat_scene(*r, world, sp, error)); }
#endif
            if (c.kind == 3) { s = rn::test_scene_settings(); ecs::Entity camera; JAGE_CHECK(rn::test::build_graph_scene(*r, world, camera, error)); }
        }
        if (!error.empty()) { std::printf("    %s: %s\n", c.name, error.c_str()); continue; }
        s.aa_method = rn::AaMethod::Temporal;
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        rn::test::VelocityReader* velocity = reader.get();
        r->add_feature(std::move(reader));
        std::vector<std::uint8_t> img;
        float largest = 0;
        std::size_t at = 0;
        std::uint32_t at_phase = 0;
        for (std::uint32_t f = 0; f < 8; ++f) {
            JAGE_CHECK(r->render_to_image(*w, s, img, error));
            JAGE_CHECK(velocity->saw_velocity && (r->frame_jitter().pixels[0] != 0 || r->frame_jitter().pixels[1] != 0));
            const std::vector<float> motion = velocity->pixels();
            for (std::size_t k = 0; k < motion.size(); ++k)
                if (std::fabs(motion[k]) > largest) { largest = std::fabs(motion[k]); at = k / 2; at_phase = f; }
        }
        const rn::RenderStats& st = r->stats();
        std::printf("    %s: the largest motion over eight phases %.5f pixels (impostors %u, far-field proxies drawn %u)\n", c.name, static_cast<double>(largest), st.impostors, st.hlod_proxy_draws);
        const std::uint32_t width = std::max(velocity->width(), 1u);
        if (c.kind == 1) std::printf("    %s: at pixel (%zu, %zu) in phase %u\n", c.name, at % width, at / width, at_phase);
        JAGE_CHECK(largest < 0.01f);
        if (c.kind == 0) JAGE_CHECK(st.impostors > 0);
    }
}

// An orthographic camera projects the sky's directions to w 0, where no jitter reaches: the sky writes zero motion under jitter.
JAGE_TEST(taa, an_orthographic_camera_writes_zero_sky_motion_under_jitter) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::Camera* c = ps.world.get<rn::Camera>(ps.camera);
    c->orthographic = true; c->ortho_size = 4; c->clear_flags = rn::CameraClearFlags::Skybox;
    ps.world.get<jage::scene::Transform>(ps.camera)->rotation = {};
    ps.world.advance_tick();
    rn::RenderSettings s = plain_settings();
    s.aa_method = rn::AaMethod::Temporal;
    auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = reader.get();
    ps.r->add_feature(std::move(reader));
    std::vector<std::uint8_t> img;
    float largest = 0;
    for (std::uint32_t f = 0; f < 8; ++f) {
        JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
        JAGE_CHECK(velocity->saw_velocity && (ps.r->frame_jitter().pixels[0] != 0 || ps.r->frame_jitter().pixels[1] != 0));
        largest = std::max(largest, largest_motion(velocity->pixels()));
    }
    std::printf("    orthographic camera over sky and boxes: the largest motion over eight phases %.5f pixels\n", static_cast<double>(largest));
    JAGE_CHECK(largest < 0.01f);
}

// The fade stipple turns with the phase: over eight phases every pixel of a box dissolving at its user value 128 of 255 shows in four
// frames; the shadow casters keep phase 0, so the sun's tile drawn at phase 3 is the tile drawn at phase 0, byte for byte.
JAGE_TEST(taa, a_lod_fade_resolves_to_a_blend_and_shadow_tiles_keep_phase_zero) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::GpuMaterial fade;
    fade.base_color[0] = 0; fade.base_color[1] = 1; fade.base_color[2] = 0;
    fade.flags |= rn::kUserValueFade;
    ps.r->bind_material(0x7AA0013, ps.r->materials().add("taa/fade", fade, "Unlit", false, false));
    rn::RenderSettings s = plain_settings();
    s.aa_method = rn::AaMethod::Temporal;
    s.shadows = true;
    s.sun_shadow_cache = false;
    ps.world.get<jage::scene::Transform>(ps.camera)->position = {0, 1.0f, 4};
    ps.world.get<jage::scene::Transform>(ps.camera)->rotation = {};
    ps.world.advance_tick();
    ps.world.get<rn::Light>(ps.sun)->shadows = true;  // the sun casts the dissolving box's shadow
    ps.world.advance_tick();
    rn::DrawParams p;
    p.mesh = 0x7AA0001; p.material = 0x7AA0013;
    const rn::Mat4 at = rn::Mat4::translation(0, 1.0f, 1.0f);
    const std::uint32_t half = 0x80000000u | 128u;
    std::vector<float> atlas0, atlas3;
    std::uint32_t side = 0;
    std::vector<std::uint8_t> img;
    for (std::uint32_t f = 0; f < 8; ++f) {
        ps.r->draw_mesh(p, at, half);
        JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
        if (ps.r->frame_jitter().phase == 0) JAGE_CHECK(ps.r->read_shadow_atlas(atlas0, side));
        if (ps.r->frame_jitter().phase == 3) JAGE_CHECK(ps.r->read_shadow_atlas(atlas3, side));
    }
    // the box's middle after the eight phases: half of them drew it, so the resolved pixel lies between the box's green and what stands behind it
    std::vector<std::uint8_t> behind;
    ps.r->reset_history();
    for (std::uint32_t f = 0; f < 8; ++f) JAGE_CHECK(ps.r->render_to_image(ps.world, s, behind, error));
    std::size_t inside = 0, blended = 0;
    int least = 255, most = 0;
    for (std::uint32_t y = s.height / 2 - 8; y < s.height / 2 + 8; ++y)
        for (std::uint32_t x = s.width / 2 - 8; x < s.width / 2 + 8; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4;
            ++inside;
            least = std::min(least, static_cast<int>(img[i + 1])); most = std::max(most, static_cast<int>(img[i + 1]));
            if (img[i + 1] > behind[i + 1] + 20 && img[i + 1] < 235 && img[i] < behind[i] - 10) ++blended;
        }
    std::printf("    %zu of %zu pixels in the box's middle are a blend of the box and the ground behind it (green %d to %d); shadow atlas at phase 0 and 3 equal %d (%u texels a side)\n", blended, inside, least, most, atlas0 == atlas3 ? 1 : 0, side);
    JAGE_CHECK(inside > 0 && blended == inside);
    JAGE_CHECK(!atlas0.empty() && atlas0 == atlas3);
}

// The wide motion output at four samples: a multisampled frame in the motion form draws under the platform's validation without a message.
JAGE_TEST(taa, a_four_sample_motion_frame_draws_without_a_validation_message) {
    Gpu g;
    if (!g.start()) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    rn::RenderSettings s = plain_settings();
    s.msaa = 4;
    s.forward_targets = rn::ForwardTargets::Motion;
    const jage::rhi::ValidationCount before = jage::rhi::validation_count_in_process();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
    JAGE_CHECK(ps.r->stats().velocity);
    const jage::rhi::ValidationCount after = jage::rhi::validation_count_in_process();
    const jage::rhi::Backend backend = g.dev->capabilities().backend;
    const bool counted = backend == jage::rhi::Backend::Vulkan || backend == jage::rhi::Backend::D3D12;
    std::printf("    a 4-sample motion frame on %.*s: %llu validation messages (validating devices %u), %llu GPU errors\n", static_cast<int>(jage::rhi::backend_name(backend).size()), jage::rhi::backend_name(backend).data(),
                static_cast<unsigned long long>(after.messages - before.messages), after.devices, static_cast<unsigned long long>(g.dev->gpu_errors()));
    // a backend whose layer the process counts proves nothing without a device that ran it
    JAGE_CHECK(!counted || after.devices > 0);
    JAGE_CHECK(after.messages == before.messages && g.dev->gpu_errors() == 0);
}

// A reference-offset frame before any frame leaves the renderer fresh: drawn with another pose and another sun than frame 0, the frames
// after it and their motion are byte for byte those of a renderer that drew none (the skinned box's previous pose included).
JAGE_TEST(taa, a_reference_frame_before_any_frame_leaves_the_renderer_fresh) {
    Gpu g;
    if (!g.start()) return;
    MotionScene a, b;
    std::string error;
    JAGE_CHECK(a.build_motion(*g.dev, error) && b.build_motion(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    auto reader_a = std::make_unique<rn::test::VelocityReader>(*g.dev), reader_b = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* va = reader_a.get();
    rn::test::VelocityReader* vb = reader_b.get();
    a.r->add_feature(std::move(reader_a));
    b.r->add_feature(std::move(reader_b));
    for (MotionScene* m : {&a, &b}) { m->world.get<rn::Light>(m->sun)->shadows = true; m->world.advance_tick(); }
    rn::RenderSettings s = plain_settings();
    s.shadows = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.forward_targets = rn::ForwardTargets::Motion;
    rn::RenderSettings ref = s;
    ref.reference_offset = true;
    ref.reference_offset_pixels[0] = 0.3f;
    ref.reference_offset_pixels[1] = 0.2f;
    // the reference frame: another pose and a sun two degrees on
    a.step(0.3f);
    a.world.get<jage::scene::Transform>(a.sun)->rotation = rn::quat_from_euler_degrees(-52, 30, 0);
    a.world.advance_tick();
    std::vector<std::uint8_t> ia, ib, first;
    const std::uint64_t errors_before = jage::core::diagnostic_counts().error;
    JAGE_CHECK(a.r->render_to_image(a.world, ref, first, error));
    const std::uint64_t reference_errors = jage::core::diagnostic_counts().error - errors_before;
    const std::uint32_t reference_atlas = a.r->stats().shadow_atlas;
    a.world.get<jage::scene::Transform>(a.sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
    std::size_t apart[2] = {0, 0};
    bool motion_equal[2] = {false, false};
    for (int k = 0; k < 2; ++k) {
        a.step(0.1f * static_cast<float>(k));
        b.step(0.1f * static_cast<float>(k));
        JAGE_CHECK(a.r->render_to_image(a.world, s, ia, error));
        JAGE_CHECK(b.r->render_to_image(b.world, s, ib, error));
        for (std::size_t i = 0; i < ia.size() && i < ib.size(); ++i) if (ia[i] != ib[i]) ++apart[k];
        motion_equal[k] = va->pixels() == vb->pixels();
    }
    std::size_t drawn = 0;
    for (const std::uint8_t v : first) if (v != 0) ++drawn;
    std::printf("    the reference frame drew %zu bytes with %llu errors and a shadow atlas of side %u; frames 0 and 1 after it %zu and %zu bytes apart from a renderer that drew none, motion equal %d and %d\n",
                drawn, static_cast<unsigned long long>(reference_errors), reference_atlas, apart[0], apart[1], motion_equal[0] ? 1 : 0, motion_equal[1] ? 1 : 0);
    JAGE_CHECK(drawn > 0 && reference_errors == 0 && reference_atlas == 0);
    JAGE_CHECK(apart[0] == 0 && apart[1] == 0 && motion_equal[0] && motion_equal[1]);
}

// Reference frames plan and draw no shadow: 15 of them between frames N and N + 1 (a shadowed sun, two spots that turn at N, a moving
// layer every second frame, a box that has stood 29 frames at N) leave frame N + 1 and both atlases those of a run without them.
JAGE_TEST(taa, reference_frames_leave_the_shadow_caches_and_atlas_alone) {
    Gpu g;
    if (!g.start()) return;
    MotionScene a, b;
    std::string error;
    JAGE_CHECK(a.build_motion(*g.dev, error) && b.build_motion(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::vector<ecs::Entity> spots[2];
    for (int k = 0; k < 2; ++k) {
        MotionScene* m = k == 0 ? &a : &b;
        m->world.get<rn::Light>(m->sun)->shadows = true;
        const ecs::TypeId light_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        for (const float x : {1.5f, -0.5f}) {
            const ecs::Entity spot = m->world.create(light_types);
            spots[k].push_back(spot);
            m->world.get<jage::scene::Transform>(spot)->position = {x, 3.0f, 2.0f};
            m->world.get<jage::scene::Transform>(spot)->rotation = rn::quat_from_euler_degrees(-80, 0, 0);
            rn::Light* l = m->world.get<rn::Light>(spot);
            l->kind = rn::LightKind::Spot; l->range = 8; l->spot_angle = 90; l->shadows = true;
            rn::set_reference_intensity(*l, 1);
        }
        m->world.advance_tick();
    }
    rn::RenderSettings s = plain_settings();
    s.shadows = true;
    s.local_shadow_moving_interval = 2;
    s.sun_shadow_update = 4;  // the sun's moving tiles draw on every 1st, 2nd, 4th or 8th frame by level: a stray frame count would show
    std::vector<std::uint8_t> ia, ib;
    // the box moves on frames 1 to 9 and stands on 10 to 38: at frame N (38) it has stood 29 frames, one short of rest
    std::uint32_t drawn_n = 0, moving_layers = 0;
    for (int f = 0; f < 39; ++f) {
        const float x = 0.05f * static_cast<float>(std::min(f, 9));
        for (int k = 0; k < 2; ++k) {
            MotionScene* m = k == 0 ? &a : &b;
            m->step(x);
            if (f == 38) {
                // both spots turn half a degree at frame N: both static tiles draw
                for (const ecs::Entity e : spots[k]) m->world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-79.5f, 0, 0);
                m->world.advance_tick();
            }
            JAGE_CHECK(m->r->render_to_image(m->world, s, k == 0 ? ia : ib, error));
            if (k == 1 && f >= 36) moving_layers += m->r->stats().local_shadow_views_moving;
        }
    }
    drawn_n = b.r->stats().local_shadow_views_rendered;
    rn::RenderSettings ref = s;
    ref.reference_offset = true;
    // 15 reference frames, a count coprime to the moving layer's and the sun's intervals
    for (int k = 0; k < 15; ++k) {
        ref.reference_offset_pixels[0] = static_cast<float>(k % 4) * 0.25f - 0.375f;
        ref.reference_offset_pixels[1] = static_cast<float>(k / 4) * 0.25f - 0.375f;
        JAGE_CHECK(a.r->render_to_image(a.world, ref, ia, error));
    }
    // frame N + 1: the box moves again before it came to rest, so the static spot tiles stay cached
    a.step(0.6f);
    b.step(0.6f);
    JAGE_CHECK(a.r->render_to_image(a.world, s, ia, error) && b.r->render_to_image(b.world, s, ib, error));
    const std::uint32_t drawn_n1 = b.r->stats().local_shadow_views_rendered, cached_n1 = b.r->stats().local_shadow_views_cached;
    const std::uint32_t drawn_n1_a = a.r->stats().local_shadow_views_rendered, cached_n1_a = a.r->stats().local_shadow_views_cached;
    std::vector<float> atlas_a, atlas_b, local_a, local_b;
    std::uint32_t side_a = 0, side_b = 0, lside_a = 0, lside_b = 0;
    JAGE_CHECK(a.r->read_shadow_atlas(atlas_a, side_a) && b.r->read_shadow_atlas(atlas_b, side_b));
    JAGE_CHECK(a.r->read_local_shadow_atlas(local_a, lside_a) && b.r->read_local_shadow_atlas(local_b, lside_b));
    std::size_t apart = 0, atlas_apart = 0, local_apart = 0;
    for (std::size_t i = 0; i < ia.size() && i < ib.size(); ++i) if (ia[i] != ib[i]) ++apart;
    for (std::size_t i = 0; i < atlas_a.size() && i < atlas_b.size(); ++i) if (atlas_a[i] != atlas_b[i]) ++atlas_apart;
    for (std::size_t i = 0; i < local_a.size() && i < local_b.size(); ++i) if (local_a[i] != local_b[i]) ++local_apart;
    std::printf("    frame N drew %u spot faces (moving layers in the last three frames %u), N + 1 drew %u and kept %u cached (after the reference frames %u and %u); after 15 reference frames frame N + 1 %zu bytes apart, the sun atlas %zu texels, the spots' atlas %zu texels (%u, %u a side)\n",
                drawn_n, moving_layers, drawn_n1, cached_n1, drawn_n1_a, cached_n1_a, apart, atlas_apart, local_apart, side_a, lside_a);
    JAGE_CHECK(drawn_n == 2 && moving_layers > 0 && drawn_n1 == 0 && cached_n1 == 2 && drawn_n1_a == 0 && cached_n1_a == 2);
    JAGE_CHECK(side_a == side_b && lside_a == lside_b && !atlas_a.empty() && !local_a.empty());
    JAGE_CHECK(apart == 0 && atlas_apart == 0 && local_apart == 0);
}

namespace {
struct MethodRefusalCapture {
    std::vector<std::string> lines;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Info && d.message.rfind("aa.method ", 0) == 0) static_cast<MethodRefusalCapture*>(user)->lines.emplace_back(d.message);
    }
};

// A wall that moves right and, before it, four blended boxes that move left, their front faces alone drawn; the camera stands still.
struct ReactiveScene {
    std::unique_ptr<rn::Renderer> r;
    ecs::World world;
    ecs::Entity wall, quads[4];
    static constexpr float kQuadX[4] = {-2.4f, -0.8f, 0.8f, 2.4f};
    static constexpr std::uint64_t kPane = 0x7AB0020, kLate = 0x7AB0021, kWater = 0x7AB0022;
    bool build(jage::rhi::Device& dev, std::string& error) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        r = std::make_unique<rn::Renderer>(dev);
        if (!r->init(error)) return false;
        r->bind_mesh(0x7AB0001, r->meshes().add_primitive("taa/reactive-cube", rn::make_cube(1)));
        rn::GpuMaterial grey;
        grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.5f;
        grey.flags |= rn::kUnlit;
        r->bind_material(0x7AB0010, r->materials().add("taa/reactive-wall", grey, "Unlit", false, false));
        using F = rn::BlendMode;
        const F modes[4] = {F::Alpha, F::Premultiply, F::Additive, F::Multiply};
        for (std::uint32_t k = 0; k < 4; ++k) {
            rn::GpuMaterial m;
            m.flags |= rn::kUnlit | rn::kTransparent;
            m.base_color[0] = m.base_color[1] = m.base_color[2] = modes[k] == F::Multiply ? 0.5f : 0.25f;
            m.base_color[3] = modes[k] == F::Alpha || modes[k] == F::Premultiply ? 0.5f : 1.0f;
            if (modes[k] == F::Premultiply) m.flags |= rn::kAlphaPremultiply;
            if (modes[k] == F::Multiply) m.flags |= rn::kAlphaModulate;
            m.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, modes[k], false, rn::RenderFace::Front));
            r->bind_material(0x7AB0011 + k, r->materials().add("taa/reactive-quad-" + std::to_string(k), m, "Unlit", true, false));
        }
        // a blended pane that owns its motion at a quarter of the history, and an opaque drawn after the depth copy
        rn::GpuMaterial pane;
        pane.flags |= rn::kUnlit | rn::kTransparent;
        pane.base_color[3] = 0.5f;
        rn::set_temporal_response(pane, rn::TemporalResponse::SurfaceReactive, 0.25f);
        r->bind_material(kPane, r->materials().add("taa/reactive-pane", pane, "Unlit", true, false));
        rn::GpuMaterial late;
        late.flags |= rn::kUnlit;
        late.queue = 2990;
        r->bind_material(kLate, r->materials().add("taa/reactive-late", late, "Unlit", false, false));
        // the water material with its family default: nothing stated
        rn::MaterialAsset water;
        water.shader = std::string(rn::kJageWater);
        water.water.kind = rn::WaterSurfaceKind::Lake;
        water.water.normal_strength = 0.0f;
        water.water.foam = 0.0f;
        water.water.clarity = 0.1f;  // opaque enough for the surface to own the motion
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader no_texture = [](const std::string&, jage::assets::Image&) { return false; };
        const std::uint32_t water_index = rn::add_material_asset(r->materials(), r->textures(), "taa/reactive-water", water, no_texture, issues);
        if (water_index == 0xFFFFFFFFu) { error = issues.empty() ? "the water material was not added" : issues.front(); return false; }
        r->bind_material(kWater, water_index);
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t material, jage::schema::Vec3 at, jage::schema::Vec3 scale) {
            const ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            world.get<jage::scene::Transform>(e)->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = 0x7AB0001;
            mr->material.id = material;
            return e;
        };
        wall = add(0x7AB0010, {0, 0, -8}, {60, 20, 0.2f});
        for (std::uint32_t k = 0; k < 4; ++k) quads[k] = add(0x7AB0011 + k, {kQuadX[k], 0, -6}, {1.2f, 1.2f, 0.02f});
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        const ecs::Entity camera = world.create(camera_types);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 50; c->msaa = 4; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0.2f, 0.3f, 0.4f, 1};
        world.advance_tick();
        return true;
    }
    void step(float wall_step, float quad_step) {
        world.get<jage::scene::Transform>(wall)->position.x += wall_step;
        for (const ecs::Entity q : quads) world.get<jage::scene::Transform>(q)->position.x += quad_step;
        world.advance_tick();
    }
};
}  // namespace

// The motion target at one sample has four channels and an opaque scene leaves the fourth 0; a multisampled frame keeps two.
JAGE_TEST(taa_history, the_one_sample_motion_target_carries_a_reactive_channel_and_a_multisampled_one_does_not) {
    Gpu g;
    if (!g.start()) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = reader.get();
    ps.r->add_feature(std::move(reader));
    rn::RenderSettings s = plain_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
    const std::uint32_t channels_one = velocity->channels();
    JAGE_CHECK(velocity->saw_velocity && channels_one == 4);
    float largest = 0;
    const std::vector<float> reactive = velocity->reactive();
    for (const float v : reactive) largest = std::max(largest, std::fabs(v));
    JAGE_CHECK(reactive.size() == static_cast<std::size_t>(s.width) * s.height && largest == 0.0f);
    rn::RenderSettings view = s;
    view.debug_view = rn::kReactiveDebugView;
    std::vector<float> shown;
    JAGE_CHECK(ps.r->render_to_float(ps.world, view, shown, error));
    float brightest = 0;
    for (std::size_t i = 0; i + 3 < shown.size(); i += 4) brightest = std::max({brightest, shown[i], shown[i + 1], shown[i + 2]});
    rn::RenderSettings four = s;
    four.msaa = 4;
    JAGE_CHECK(ps.r->render_to_image(ps.world, four, img, error));
    const std::uint32_t channels_four = velocity->channels();
    four.debug_view = rn::kReactiveDebugView;
    std::vector<float> shown_four;
    JAGE_CHECK(ps.r->render_to_float(ps.world, four, shown_four, error));
    float brightest_four = 0;
    for (std::size_t i = 0; i + 3 < shown_four.size(); i += 4) brightest_four = std::max({brightest_four, shown_four[i], shown_four[i + 1], shown_four[i + 2]});
    std::printf("    one sample: %u channels, largest reactive %.4f, debug view 24 at most %.4f; four samples: %u channels, debug view 24 at most %.4f\n", channels_one,
                static_cast<double>(largest), static_cast<double>(brightest), channels_four, static_cast<double>(brightest_four));
    JAGE_CHECK(!shown.empty() && brightest == 0.0f);
    JAGE_CHECK(ps.r->forward_samples(four, *ps.world.get<rn::Camera>(ps.camera)) == 1 || (channels_four == 2 && !shown_four.empty() && brightest_four == 0.0f));
}

// A device that blends every colour target alike draws a frame asked with the method as the frame of method none and says so once.
JAGE_TEST(taa_history, a_device_without_independent_blend_draws_the_frame_of_method_none) {
    const jage::test::QuietDevices quiet;
    jage::rhi::DeviceDesc dd;
    dd.name = "taa-tests";
    dd.capabilities_off = {"independent_blend"};
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device(dd);
    if (!jage::test::require_graphics_device(dev, "temporal anti-aliasing")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        JAGE_CHECK(!dev->capabilities().independent_blend && !rn::temporal_capable(dev->capabilities()));
        PlainScene ps;
        std::string error;
        JAGE_CHECK(ps.build(*dev, error));
        rn::RenderSettings s = plain_settings();
        s.msaa = 4;
        s.aa_method = rn::AaMethod::Temporal;
        MethodRefusalCapture cap;
        jage::core::set_diagnostic_sink(&MethodRefusalCapture::sink, &cap);
        std::vector<std::uint8_t> img, plain;
        bool jittered = false;
        for (std::uint32_t f = 0; f < 8; ++f) {
            JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
            jittered = jittered || ps.r->frame_jitter().pixels[0] != 0 || ps.r->frame_jitter().pixels[1] != 0;
        }
        jage::test::install_sink();
        const rn::Camera& camera = *ps.world.get<rn::Camera>(ps.camera);
        rn::RenderSettings none = s;
        none.aa_method = rn::AaMethod::None;
        JAGE_CHECK(ps.r->render_to_image(ps.world, none, plain, error));
        const std::string line = rn::feature_refusal(dev->capabilities(), "aa.method");
        std::printf("    %s; logged %zu time(s); samples %u (method none %u); jittered %d; the frame equals method none's %d\n", line.c_str(), cap.lines.size(), ps.r->forward_samples(s, camera),
                    ps.r->forward_samples(none, camera), jittered ? 1 : 0, img == plain ? 1 : 0);
        JAGE_CHECK(!line.empty() && line.find("blends and masks every colour target alike") != std::string::npos);
        JAGE_CHECK(cap.lines.size() == 1 && cap.lines[0] == line);
        JAGE_CHECK(!jittered && ps.r->forward_samples(s, camera) == ps.r->forward_samples(none, camera));
        JAGE_CHECK(!img.empty() && img == plain);
    }
    if (jage::jobs::started()) jage::jobs::stop();
}

// Without the HDR scene the method does not run on a device that could run it: the frame is method none's, and no device line is logged.
JAGE_TEST(taa_history, a_scene_without_hdr_draws_the_frame_of_method_none) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    rn::RenderSettings s = plain_settings();
    s.msaa = 4;
    s.scene_hdr = false;
    s.aa_method = rn::AaMethod::Temporal;
    JAGE_CHECK(!ps.r->temporal_method(s));
    MethodRefusalCapture cap;
    jage::core::set_diagnostic_sink(&MethodRefusalCapture::sink, &cap);
    std::vector<std::uint8_t> img, plain;
    bool jittered = false;
    for (std::uint32_t f = 0; f < 4; ++f) {
        JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
        jittered = jittered || ps.r->frame_jitter().pixels[0] != 0 || ps.r->frame_jitter().pixels[1] != 0;
    }
    jage::test::install_sink();
    const rn::Camera& camera = *ps.world.get<rn::Camera>(ps.camera);
    rn::RenderSettings none = s;
    none.aa_method = rn::AaMethod::None;
    JAGE_CHECK(ps.r->render_to_image(ps.world, none, plain, error));
    std::printf("    scene.hdr off: samples %u (method none %u); jittered %d; device lines %zu; the frame equals method none's %d\n", ps.r->forward_samples(s, camera), ps.r->forward_samples(none, camera),
                jittered ? 1 : 0, cap.lines.size(), img == plain ? 1 : 0);
    JAGE_CHECK(!jittered && ps.r->forward_samples(s, camera) == ps.r->forward_samples(none, camera) && cap.lines.empty());
    JAGE_CHECK(!img.empty() && img == plain);
}

// A blended quad before a moving wall writes its blend's reactive value and leaves the wall's motion in the target, not its own.
JAGE_TEST(taa_history, a_blended_quad_writes_its_reactive_value_and_keeps_the_motion_behind) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    ReactiveScene sc;
    std::string error;
    JAGE_CHECK(sc.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = reader.get();
    sc.r->add_feature(std::move(reader));
    rn::RenderSettings s = plain_settings();
    s.width = 320; s.height = 180;
    s.aa_method = rn::AaMethod::Temporal;
    std::vector<std::uint8_t> img;
    for (std::uint32_t f = 0; f < 4; ++f) {
        sc.step(0.05f, -0.03f);
        JAGE_CHECK(sc.r->render_to_image(sc.world, s, img, error));
    }
    JAGE_CHECK(velocity->saw_velocity && velocity->channels() == 4);
    const std::vector<float> motion = velocity->pixels(), reactive = velocity->reactive();
    JAGE_CHECK(motion.size() == static_cast<std::size_t>(s.width) * s.height * 2 && reactive.size() == static_cast<std::size_t>(s.width) * s.height);
    if (reactive.empty() || motion.empty()) return;
    // pixels per world unit at a depth: half the height over tan(fov / 2) over the depth
    const float focal = 0.5f * static_cast<float>(s.height) / std::tan(0.5f * 50.0f * 3.14159265f / 180.0f);
    const float wall_motion = 0.05f * focal / 7.9f, quad_motion = -0.03f * focal / 5.99f;
    const float pre = sc.r->frame_pre_exposure();
    const float expected[4] = {0.5f, 0.5f, std::min(std::clamp(0.25f * pre, 0.0f, 1.0f), 0.9f), 0.5f};
    const char* names[4] = {"alpha", "premultiply", "additive", "multiply"};
    const auto at = [&](float world_x) { return static_cast<int>(0.5f * static_cast<float>(s.width) + world_x * focal / 5.99f); };
    for (std::uint32_t k = 0; k < 4; ++k) {
        const float centre_x = sc.world.get<jage::scene::Transform>(sc.quads[k])->position.x;
        float low = 1e9f, high = -1e9f, motion_low = 1e9f, motion_high = -1e9f;
        for (int y = static_cast<int>(s.height) / 2 - 6; y < static_cast<int>(s.height) / 2 + 6; ++y)
            for (int x = at(centre_x) - 6; x < at(centre_x) + 6; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * s.width + static_cast<std::size_t>(x);
                low = std::min(low, reactive[i]); high = std::max(high, reactive[i]);
                motion_low = std::min(motion_low, motion[i * 2]); motion_high = std::max(motion_high, motion[i * 2]);
            }
        std::printf("    %s: reactive %.4f to %.4f (expected %.4f), motion x %.3f to %.3f pixels (the wall's %.3f, the quad's own %.3f)\n", names[k], static_cast<double>(low), static_cast<double>(high),
                    static_cast<double>(expected[k]), static_cast<double>(motion_low), static_cast<double>(motion_high), static_cast<double>(wall_motion), static_cast<double>(quad_motion));
        JAGE_CHECK(std::fabs(low - expected[k]) < 1.0f / 255.0f && std::fabs(high - expected[k]) < 1.0f / 255.0f);
        JAGE_CHECK(std::fabs(motion_low - wall_motion) < 0.01f && std::fabs(motion_high - wall_motion) < 0.01f && std::fabs(motion_low - quad_motion) > 4.0f * 0.25f);
    }
    // outside the quads the wall writes 0
    float outside = 0;
    for (std::uint32_t x = 0; x < s.width; ++x) outside = std::max(outside, std::fabs(reactive[static_cast<std::size_t>(10) * s.width + x]));
    rn::RenderSettings view = s;
    view.debug_view = rn::kReactiveDebugView;
    std::vector<float> shown;
    JAGE_CHECK(sc.r->render_to_float(sc.world, view, shown, error));
    const std::size_t mid = (static_cast<std::size_t>(s.height / 2) * s.width + static_cast<std::size_t>(at(sc.world.get<jage::scene::Transform>(sc.quads[0])->position.x))) * 4;
    std::printf("    outside the quads at most %.4f; debug view 24 inside the alpha quad %.4f\n", static_cast<double>(outside), shown.size() > mid ? static_cast<double>(shown[mid]) : -1.0);
    JAGE_CHECK(outside == 0.0f);
    JAGE_CHECK(shown.size() > mid && std::fabs(shown[mid] - 0.5f) < 0.02f);
}

// A full-screen pass with a reactive value lays it over its coverage in a frame of the method: a blending pass by its alpha, over what
// a blended quad left; a pass that blends nothing over the whole frame; the motion behind stays and the colour is the pass's without the value.
JAGE_TEST(taa_history, a_full_screen_pass_lays_its_reactive_value_over_its_coverage) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    ReactiveScene sc;
    std::string error;
    JAGE_CHECK(sc.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::FullscreenFeatureDesc d;
    d.name = "band";
    const jage::shaders::ProjectRootScope root_scope(JAGE_RENDERER_FIXTURES);
    d.shader = std::string(JAGE_RENDERER_FIXTURES) + "/shaders/reactive_band.slang";
    d.entry = "fsBand";
    d.event = rn::RenderPassEvent::AfterRenderingTransparents;
    d.blend = true;
    d.reactive = 0.6f;
    d.params[0] = 0.5f; d.params[4] = 0.9f; d.params[5] = 0.1f; d.params[6] = 0.1f;
    sc.r->add_feature(std::make_unique<rn::FullscreenFeature>(d));
    rn::FullscreenFeature* band = nullptr;
    for (const std::unique_ptr<rn::RendererFeature>& f : sc.r->features()) if (f->name() == "band") band = static_cast<rn::FullscreenFeature*>(f.get());
    auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = reader.get();
    sc.r->add_feature(std::move(reader));
    JAGE_CHECK(band != nullptr);
    if (band == nullptr) return;
    rn::RenderSettings s = plain_settings();
    s.width = 320; s.height = 180;
    s.aa_method = rn::AaMethod::Temporal;
    std::vector<float> with_value, without_value;
    sc.step(0.05f, 0.0f);
    JAGE_CHECK(sc.r->render_to_float(sc.world, s, with_value, error));
    sc.step(0.05f, 0.0f);
    JAGE_CHECK(sc.r->render_to_float(sc.world, s, with_value, error));
    JAGE_CHECK(band->error().empty() && velocity->saw_velocity && velocity->channels() == 4);
    const std::vector<float> motion = velocity->pixels(), reactive = velocity->reactive();
    JAGE_CHECK(reactive.size() == static_cast<std::size_t>(s.width) * s.height && motion.size() == reactive.size() * 2);
    if (reactive.empty() || motion.size() != reactive.size() * 2) return;
    const float focal = 0.5f * static_cast<float>(s.height) / std::tan(0.5f * 50.0f * 3.14159265f / 180.0f);
    const float wall_motion = 0.05f * focal / 7.9f;
    const auto column = [&](float world_x) { return static_cast<std::size_t>(0.5f * static_cast<float>(s.width) + world_x * focal / 5.99f); };
    const std::size_t row = static_cast<std::size_t>(s.height / 2) * s.width, top = static_cast<std::size_t>(10) * s.width;
    // the wall's row 10: 0.6 times the pass's alpha 0.5 on the left, nothing on the right; inside the alpha quad the value over its 0.5
    const float left = reactive[top + 40], right = reactive[top + 280], on_quad = reactive[row + column(ReactiveScene::kQuadX[0])], off_quad = reactive[row + column(ReactiveScene::kQuadX[3])];
    const float left_motion = motion[(top + 40) * 2];
    // the lowest fifth, which the pass discards: no value on either half
    const std::size_t low = static_cast<std::size_t>(165) * s.width;
    const float discarded = std::max(reactive[low + 40], reactive[low + 280]);
    std::printf("    where the pass discards (row 165): %.4f\n", static_cast<double>(discarded));
    JAGE_CHECK(discarded == 0.0f);
    std::printf("    blending pass, reactive 0.6 at alpha 0.5: left %.4f, right %.4f, over the alpha quad %.4f (expected %.4f), the quad outside the pass %.4f; the wall's motion under the pass %.3f pixels (%.3f)\n",
                static_cast<double>(left), static_cast<double>(right), static_cast<double>(on_quad), 0.3 + 0.5 * 0.7, static_cast<double>(off_quad), static_cast<double>(left_motion), static_cast<double>(wall_motion));
    JAGE_CHECK(std::fabs(left - 0.3f) < 1.0f / 255.0f && right == 0.0f && std::fabs(on_quad - 0.65f) < 2.0f / 255.0f && std::fabs(off_quad - 0.5f) < 1.0f / 255.0f);
    JAGE_CHECK(std::fabs(left_motion - wall_motion) < 0.01f);
    // the same frame without the value: the pass blends itself, and the colour is the layered one's within a level
    band->desc().reactive = 0.0f;
    JAGE_CHECK(sc.r->render_to_float(sc.world, s, without_value, error));
    const std::vector<float> silent = velocity->reactive();
    float colour_apart = 0;
    {
        // one more frame with the value at the same wall position, so both colours are of one scene state and one phase apart only
        band->desc().reactive = 0.6f;
        std::vector<float> one, two;
        std::unique_ptr<rn::Renderer>& r = sc.r;
        r->reset_history();
        JAGE_CHECK(r->render_to_float(sc.world, s, one, error));
        band->desc().reactive = 0.0f;
        r->reset_history();
        JAGE_CHECK(r->render_to_float(sc.world, s, two, error));
        JAGE_CHECK(one.size() == two.size() && !one.empty());
        for (std::size_t i = 0; i < one.size() && i < two.size(); ++i) colour_apart = std::max(colour_apart, std::fabs(one[i] - two[i]));
        // the discarded fifth holds the scene: the wall's grey on either half, as the pass without the value leaves it
        const std::size_t at = (static_cast<std::size_t>(165) * s.width + 40) * 4, right_at = (static_cast<std::size_t>(165) * s.width + 280) * 4, covered = (static_cast<std::size_t>(10) * s.width + 40) * 4;
        const bool sized = one.size() == static_cast<std::size_t>(s.width) * s.height * 4;
        JAGE_CHECK(sized);
        if (sized) {
            std::printf("    colour where the pass discards %.4f (right half %.4f), where it covers %.4f\n", static_cast<double>(one[at]), static_cast<double>(one[right_at]), static_cast<double>(one[covered]));
            JAGE_CHECK(one[at] == two[at] && one[at] == one[right_at] && one[at] > 0.0f && std::fabs(one[covered] - one[at]) > 0.05f);
        }
    }
    float silent_most = 0;
    for (std::size_t x = 0; x < s.width; ++x) silent_most = std::max(silent_most, silent.empty() ? 1.0f : silent[top + x]);
    std::printf("    without the value: row 10 at most %.4f; the colour with and without the value at most %.5f apart\n", static_cast<double>(silent_most), static_cast<double>(colour_apart));
    JAGE_CHECK(silent_most == 0.0f && colour_apart <= 1.0f / 255.0f);
    // a pass that blends nothing covers the frame: its value everywhere, over the quads too
    band->desc().blend = false;
    band->desc().reactive = 0.6f;
    std::vector<float> whole_frame;
    JAGE_CHECK(sc.r->render_to_float(sc.world, s, whole_frame, error));
    const std::vector<float> whole = velocity->reactive();
    float whole_low = 1e9f, whole_high = -1e9f;
    for (const float v : whole) { whole_low = std::min(whole_low, v); whole_high = std::max(whole_high, v); }
    // the method off: the pass draws as ever and no channel takes a value
    rn::RenderSettings off = s;
    off.aa_method = rn::AaMethod::None;
    off.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(sc.r->render_to_float(sc.world, off, whole_frame, error));
    const std::vector<float> none = velocity->reactive();
    // the quads still write their own under ForwardTargets::Motion at one sample; the wall's row holds the pass's absence
    float none_row = 0;
    for (std::size_t x = 0; x < s.width && !none.empty(); ++x) none_row = std::max(none_row, std::fabs(none[top + x]));
    std::printf("    a pass that blends nothing: %.4f to %.4f over the frame; with the method off the wall's row at most %.4f\n", static_cast<double>(whole_low), static_cast<double>(whole_high), static_cast<double>(none_row));
    JAGE_CHECK(!whole.empty() && std::fabs(whole_low - 0.6f) < 1.0f / 255.0f && whole_high <= 0.9f + 1.0f / 255.0f);
    JAGE_CHECK(!none.empty() && none_row == 0.0f);
}

// The JSON key of a FullScreenPass reaches its description, and a value outside 0 to 1 refuses the feature.
JAGE_TEST(taa_history, a_full_screen_pass_reads_its_reactive_key_and_refuses_another_value) {
    const auto feature = [](std::string_view reactive, std::string& error) {
        jage::core::json::Value d;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse("{\"type\": \"FullScreenPass\", \"name\": \"band\", \"shader\": \"shaders/reactive_band.slang\", \"entry\": \"fsBand\", \"blend\": true, \"reactive\": " + std::string(reactive) + "}", d, perr));
        error.clear();
        return rn::make_feature(d, JAGE_RENDERER_FIXTURES, error);
    };
    std::string error;
    const std::unique_ptr<rn::RendererFeature> made = feature("0.6", error);
    JAGE_CHECK(made != nullptr && error.empty());
    if (made != nullptr) JAGE_CHECK(static_cast<rn::FullscreenFeature*>(made.get())->desc().reactive == 0.6f && static_cast<rn::FullscreenFeature*>(made.get())->desc().blend);
    for (const std::string_view bad : {std::string_view("1.5"), std::string_view("-0.1"), std::string_view("\"high\"")}) {
        const bool refused = feature(bad, error) == nullptr && error == "FullScreenPass reactive takes 0 to 1";
        if (!refused) std::printf("    %.*s: %s\n", static_cast<int>(bad.size()), bad.data(), error.c_str());
        JAGE_CHECK(refused);
    }
}

// A pipeline key holds the response Auto resolves to, so a silent material shares the pipelines of one that states it.
JAGE_TEST(taa_history, an_auto_response_packs_as_the_response_it_resolves_to) {
    rn::RenderState silent, reactive, surface;
    silent.blend = reactive.blend = surface.blend = true;
    reactive.response = rn::TemporalResponse::Reactive;
    surface.response = rn::TemporalResponse::Surface;
    JAGE_CHECK(rn::make_render_state(silent) != rn::make_render_state(reactive));
    JAGE_CHECK(rn::resolved_render_state(rn::make_render_state(silent), true) == rn::make_render_state(reactive) && rn::resolved_render_state(rn::make_render_state(silent), false) == rn::make_render_state(surface));
    JAGE_CHECK(rn::resolved_render_state(rn::make_render_state(surface), true) == rn::make_render_state(surface));
    // common.slang reads the packed blend factors and the response by number
    using B = jage::rhi::BlendFactor;
    using T = rn::TemporalResponse;
    JAGE_CHECK(static_cast<int>(B::One) == 1 && static_cast<int>(B::SrcColor) == 2 && static_cast<int>(B::SrcAlpha) == 4 && static_cast<int>(B::DstColor) == 6);
    JAGE_CHECK(static_cast<int>(T::Auto) == 0 && static_cast<int>(T::Surface) == 1 && static_cast<int>(T::Reactive) == 2 && static_cast<int>(T::SurfaceReactive) == 5);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(jage::shaders::engine_library_path(), "renderer/common.slang"), text));
    JAGE_CHECK(text.find("kBlendOne = 1u, kBlendSrcColor = 2u, kBlendSrcAlpha = 4u, kBlendDstColor = 6u;") != std::string::npos);
    JAGE_CHECK(text.find("kResponseAuto = 0u, kResponseSurface = 1u, kResponseReactive = 2u, kResponseSurfaceReactive = 5u;") != std::string::npos);
}

// An opaque that states None writes no linear depth in the depth form either, as the mask table's depth column says.
JAGE_TEST(taa_history, an_opaque_that_states_none_leaves_the_linear_depth_of_the_depth_form) {
    Gpu g;
    if (!g.start()) return;
    ReactiveScene sc;
    std::string error;
    JAGE_CHECK(sc.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    for (std::uint32_t k = 0; k < 2; ++k) {
        rn::GpuMaterial m;
        m.flags |= rn::kUnlit;
        rn::set_temporal_response(m, k == 0 ? rn::TemporalResponse::Surface : rn::TemporalResponse::None);
        sc.r->bind_material(0x7AB0040 + k, sc.r->materials().add(k == 0 ? "taa/depth-surface" : "taa/depth-none", m, "Unlit", false, false));
        sc.world.get<rn::MeshRenderer>(sc.quads[k == 0 ? 1 : 2])->material.id = 0x7AB0040 + k;
    }
    sc.world.advance_tick();
    rn::FullscreenFeatureDesc d;
    d.name = "depth view";
    const jage::shaders::ProjectRootScope root_scope(JAGE_RENDERER_FIXTURES);
    d.shader = std::string(JAGE_RENDERER_FIXTURES) + "/shaders/reactive_band.slang";
    d.entry = "fsDepth";
    d.event = rn::RenderPassEvent::AfterRenderingTransparents;
    sc.r->add_feature(std::make_unique<rn::FullscreenFeature>(d));
    rn::RenderSettings s = plain_settings();
    s.width = 320; s.height = 180;
    s.forward_targets = rn::ForwardTargets::Depth;
    std::vector<float> image;
    JAGE_CHECK(sc.r->render_to_float(sc.world, s, image, error));
    const bool sized = image.size() == static_cast<std::size_t>(s.width) * s.height * 4;
    JAGE_CHECK(sized);
    if (!sized) { std::printf("    %s\n", error.c_str()); return; }
    const float focal = 0.5f * static_cast<float>(s.height) / std::tan(0.5f * 50.0f * 3.14159265f / 180.0f);
    const auto depth_at = [&](float world_x) { return image[(static_cast<std::size_t>(s.height / 2) * s.width + static_cast<std::size_t>(0.5f * static_cast<float>(s.width) + world_x * focal / 5.99f)) * 4] * 16.0f; };
    const float surface = depth_at(ReactiveScene::kQuadX[1]), none = depth_at(ReactiveScene::kQuadX[2]), wall = depth_at(0.0f);
    std::printf("    depth form: an opaque that states Surface %.3f m (5.99), one that states None %.3f m, the wall %.3f m (7.9)\n", static_cast<double>(surface), static_cast<double>(none), static_cast<double>(wall));
    JAGE_CHECK(std::fabs(surface - 5.99f) < 0.02f && std::fabs(wall - 7.9f) < 0.02f && std::fabs(none - 5.99f) > 1.0f);
}

// A blended SurfaceReactive pane and a late opaque write their own motion in a frame of the method and none of it in any other frame.
JAGE_TEST(taa_history, surface_responses_and_late_opaques_own_their_motion_only_under_the_method) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    struct Read { float motion[3], reactive[3]; bool split; };
    const auto run = [&](bool method, Read& out) {
        ReactiveScene sc;
        std::string error;
        JAGE_CHECK(sc.build(*g.dev, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return false; }
        sc.world.get<rn::MeshRenderer>(sc.quads[0])->material.id = ReactiveScene::kPane;
        sc.world.get<rn::MeshRenderer>(sc.quads[3])->material.id = ReactiveScene::kLate;
        sc.world.get<rn::MeshRenderer>(sc.quads[1])->material.id = ReactiveScene::kWater;
        sc.world.advance_tick();
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        rn::test::VelocityReader* velocity = reader.get();
        sc.r->add_feature(std::move(reader));
        rn::RenderSettings s = plain_settings();
        s.width = 320; s.height = 180;
        s.aa_method = method ? rn::AaMethod::Temporal : rn::AaMethod::None;
        s.forward_split = rn::ForwardSplit::Always;
        std::vector<std::uint8_t> img;
        for (std::uint32_t f = 0; f < 4; ++f) {
            sc.step(0.05f, -0.03f);
            JAGE_CHECK(sc.r->render_to_image(sc.world, s, img, error));
        }
        out.split = sc.r->stats().forward_split;
        const std::vector<float> motion = velocity->pixels(), reactive = velocity->reactive();
        if (velocity->channels() != 4 || reactive.empty()) return false;
        const float focal = 0.5f * static_cast<float>(s.height) / std::tan(0.5f * 50.0f * 3.14159265f / 180.0f);
        const ecs::Entity both[3] = {sc.quads[0], sc.quads[3], sc.quads[1]};
        for (std::uint32_t k = 0; k < 3; ++k) {
            const int x = static_cast<int>(0.5f * static_cast<float>(s.width) + sc.world.get<jage::scene::Transform>(both[k])->position.x * focal / 5.99f);
            const std::size_t i = static_cast<std::size_t>(s.height / 2) * s.width + static_cast<std::size_t>(x);
            out.motion[k] = motion[i * 2];
            out.reactive[k] = reactive[i];
        }
        return true;
    };
    Read on{}, off{};
    JAGE_CHECK(run(true, on));
    JAGE_CHECK(run(false, off));
    const float focal = 0.5f * 180.0f / std::tan(0.5f * 50.0f * 3.14159265f / 180.0f);
    const float wall_motion = 0.05f * focal / 7.9f, own_motion = -0.03f * focal / 5.99f;
    std::printf("    with the method: pane motion %.3f reactive %.4f, late opaque motion %.3f reactive %.4f (split %d); without: pane %.3f and %.4f, late opaque %.3f and %.4f (split %d); the wall's %.3f, their own %.3f\n",
                static_cast<double>(on.motion[0]), static_cast<double>(on.reactive[0]), static_cast<double>(on.motion[1]), static_cast<double>(on.reactive[1]), on.split ? 1 : 0, static_cast<double>(off.motion[0]),
                static_cast<double>(off.reactive[0]), static_cast<double>(off.motion[1]), static_cast<double>(off.reactive[1]), off.split ? 1 : 0, static_cast<double>(wall_motion), static_cast<double>(own_motion));
    JAGE_CHECK(on.split && off.split);
    JAGE_CHECK(std::fabs(on.motion[0] - own_motion) < 0.01f && std::fabs(on.reactive[0] - 0.25f) < 1.0f / 255.0f);
    JAGE_CHECK(std::fabs(on.motion[1] - own_motion) < 0.01f && on.reactive[1] == 0.0f);
    JAGE_CHECK(std::fabs(off.motion[0] - wall_motion) < 0.01f && off.reactive[0] == 0.0f);
    JAGE_CHECK(std::fabs(off.motion[1] - wall_motion) < 0.01f && off.reactive[1] == 0.0f);
    // the water, which states nothing: its own motion (the camera's over its surface, none here) and a quarter under the method, the wall's and nothing without
    std::printf("    water with the method: motion %.3f reactive %.4f; without: %.3f and %.4f\n", static_cast<double>(on.motion[2]), static_cast<double>(on.reactive[2]), static_cast<double>(off.motion[2]),
                static_cast<double>(off.reactive[2]));
    JAGE_CHECK(std::fabs(on.motion[2]) < 0.01f && std::fabs(on.reactive[2] - 0.25f) < 1.0f / 255.0f);
    JAGE_CHECK(std::fabs(off.motion[2] - wall_motion) < 0.01f && off.reactive[2] == 0.0f);
}

JAGE_TEST(taa_history, sprite_motion_and_reactivity_follow_the_material_across_a_wall) {
    Gpu g;
    if (!g.start() || !rn::temporal_capable(g.dev->capabilities())) return;
    constexpr auto modes = std::array{rn::SpriteDrawMode::Simple, rn::SpriteDrawMode::Sliced, rn::SpriteDrawMode::Tiled, rn::SpriteDrawMode::Simple};
    constexpr auto responses = std::array{rn::TemporalResponse::Surface, rn::TemporalResponse::SurfaceReactive, rn::TemporalResponse::Reactive, rn::TemporalResponse::None};
    constexpr float scales[] = {1, 0.25f, 0.5f, 1};
    constexpr float expected[] = {0, 0.25f, 0.25f, 0};
    const float focal = 90.0f / std::tan(25.0f * 3.14159265f / 180.0f);
    constexpr float step = -0.07f;
    for (float wall : {0.0f, 0.05f}) {
        ReactiveScene sc;
        std::string error;
        if (!sc.build(*g.dev, error)) { JAGE_CHECK(false); return; }
        for (const auto q : sc.quads) sc.world.destroy(q);
        std::vector<std::uint8_t> pixels(16 * 16 * 4, 0);
        for (std::size_t i = 0; i < pixels.size() / 4; ++i) {
            pixels[i * 4] = 255;
            if (i % 16 >= 4) pixels[i * 4 + 3] = 255;
        }
        constexpr std::uint16_t border[4] = {2, 2, 2, 2};
        if (!sc.r->textures().add_rgba8("taa/card", 16, 16, pixels, true)) { JAGE_CHECK(false); return; }
        const auto card = sc.r->create_sprite("taa/card", jage::assets::SpriteRect{0, 0, 16, 16}, {0.5f, 0.5f}, 16, border);
        JAGE_CHECK(card != 0);
        for (std::size_t k = 0; k < modes.size(); ++k) {
            rn::GpuMaterial m;
            m.flags = rn::kUnlit | rn::kTransparent | rn::kDoubleSided;
            m.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, false, rn::RenderFace::Both));
            rn::set_temporal_response(m, responses[k], scales[k]);
            const auto key = 0x7AB0030ull + k;
            sc.r->bind_material(key, sc.r->materials().add("taa/card-" + std::to_string(k), m, rn::kSpriteShader, true, true));
            sc.quads[k] = sc.world.create<jage::scene::Transform, rn::SpriteRenderer>();
            auto& sr = *sc.world.get<rn::SpriteRenderer>(sc.quads[k]);
            sr.sprite.id = card;
            sr.draw_mode = modes[k];
            sr.size = {1, 1};
            sr.material.id = key;
            if (responses[k] == rn::TemporalResponse::Reactive) sr.color.a = 0.5f;
        }
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        auto* velocity = reader.get();
        sc.r->add_feature(std::move(reader));
        auto s = plain_settings();
        s.width = 320; s.height = 180;
        s.aa_method = rn::AaMethod::Temporal;
        std::vector<float> resolved, sample;
        for (int j = -15; j <= 0; ++j) {
            const float f = static_cast<float>(j);
            for (std::size_t k = 0; k < modes.size(); ++k)
                sc.world.get<jage::scene::Transform>(sc.quads[k])->position = {ReactiveScene::kQuadX[k] + f * step, 0, -6};
            sc.world.get<jage::scene::Transform>(sc.wall)->position.x = f * wall;
            sc.world.advance_tick();
            if (!sc.r->render_to_float(sc.world, s, resolved, error)) { JAGE_CHECK(false); return; }
        }
        const auto motion = velocity->pixels(), reactive = velocity->reactive();
        const std::size_t count = std::size_t{s.width} * s.height;
        if (motion.size() != count * 2 || reactive.size() != count || resolved.size() != count * 4) { JAGE_CHECK(false); return; }
        std::vector<double> truth(resolved.size());
        s.aa_method = rn::AaMethod::None;
        s.reference_offset = true;
        for (int j = 0; j < 16; ++j) {
            s.reference_offset_pixels[0] = (static_cast<float>(j % 4) + 0.5f) * 0.25f - 0.5f;
            s.reference_offset_pixels[1] = (static_cast<float>(j / 4) + 0.5f) * 0.25f - 0.5f;
            if (!sc.r->render_to_float(sc.world, s, sample, error) || sample.size() != truth.size()) { JAGE_CHECK(false); return; }
            for (std::size_t i = 0; i < sample.size(); ++i) truth[i] += static_cast<double>(sample[i]) / 16;
        }
        const float behind = wall * focal / 7.9f;
        std::array<double, 4> trail{};
        for (std::size_t k = 0; k < modes.size(); ++k) {
            const float center = 160.0f + ReactiveScene::kQuadX[k] * focal / 6.0f;
            const std::size_t i = 90 * s.width + static_cast<std::size_t>(center);
            const float wanted = k < 2 ? step * focal / 6.0f : behind;
            JAGE_CHECK(std::fabs(motion[2 * i] - wanted) < 0.02f && std::fabs(motion[2 * i + 1]) < 0.02f);
            JAGE_CHECK(std::fabs(reactive[i] - expected[k]) < 0.005f);
            JAGE_CHECK(std::fabs(motion[2 * (i - 13)] - behind) < 0.02f && reactive[i - 13] == 0);
            const auto edge = static_cast<std::uint32_t>(center + 0.5f * focal / 6.0f);
            double distance = 0;
            for (std::uint32_t y = 82; y < 98; ++y) {
                for (std::uint32_t x = edge - 2; x <= edge + 2; ++x) {
                    const auto at = (std::size_t{y} * s.width + x) * 4;
                    for (std::size_t c = 0; c < 3; ++c)
                        distance += std::fabs(rn::aa_level(static_cast<double>(resolved[at + c])) - rn::aa_level(truth[at + c]));
                }
            }
            distance /= 16 * 5 * 3;
            std::printf("    sprite %zu, wall %.3f, motion %.3f, reactive %.3f, edge vs 16 offsets %.3f levels\n",
                        k, static_cast<double>(behind), static_cast<double>(motion[2 * i]), static_cast<double>(reactive[i]), distance);
            trail[k] = distance;
            JAGE_CHECK(expected[k] == 0 || distance < 16.0);
        }
        // the trail behind a moving edge: a reactive value leaves less than half of it
        JAGE_CHECK(trail[1] < 0.5 * trail[0] && trail[2] < 0.5 * trail[3]);
    }
}

namespace {
struct UnlistedKeyCapture {
    std::vector<std::string> lines;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error && d.message.find("pass key not in material_pass_keys") != std::string_view::npos) static_cast<UnlistedKeyCapture*>(user)->lines.emplace_back(d.message);
    }
};
}  // namespace

// Bug: the key list held a late opaque's outline in the colour form alone, and a frame of the method draws it in the motion form.
JAGE_TEST(taa_history, a_late_opaque_with_an_outline_draws_only_listed_keys_under_the_method) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    ReactiveScene sc;
    std::string error;
    JAGE_CHECK(sc.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::MaterialAsset toon;
    toon.name = "late-toon";
    toon.shader = "Toon";
    toon.queue = 2990;
    toon.surface.outline_width = 0.05f;
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_material_asset(sc.r->materials(), sc.r->textures(), "taa/late-toon", toon, {}, issues);
    JAGE_CHECK(index != 0xFFFFFFFFu);
    if (index == 0xFFFFFFFFu) return;
    sc.r->bind_material(0x7AB0030, index);
    sc.world.get<rn::MeshRenderer>(sc.quads[2])->material.id = 0x7AB0030;
    sc.world.advance_tick();
    rn::RenderSettings s = plain_settings();
    s.width = 320; s.height = 180;
    s.aa_method = rn::AaMethod::Temporal;
    s.forward_split = rn::ForwardSplit::Always;
    UnlistedKeyCapture cap;
    jage::core::set_diagnostic_sink(&UnlistedKeyCapture::sink, &cap);
    std::vector<std::uint8_t> img;
    bool drawn = true;
    for (std::uint32_t f = 0; f < 3; ++f) {
        sc.step(0.05f, -0.03f);
        drawn = sc.r->render_to_image(sc.world, s, img, error) && drawn;
    }
    jage::test::install_sink();
    std::printf("    a Toon material of queue 2990 with an outline under the method: %zu unlisted key(s)%s%s\n", cap.lines.size(), cap.lines.empty() ? "" : ": ", cap.lines.empty() ? "" : cap.lines.front().c_str());
    JAGE_CHECK(drawn && cap.lines.empty());
}

namespace {
void print_measure(const char* name, const rn::AaMeasure& m) {
    std::printf("    %s: E %.3f (none %.3f, msaa4 %.3f, fxaa %.3f), ripple %.3f / %.3f (floor %.3f / %.3f), pane %.3f (none %.3f), panel %.3f (none %.3f), G(1) %.3f, G(4) %.3f, band %.3f, pairs %.3f %.3f ripple %.3f; resets %u, %llu bytes\n", name,
                m.e_temporal, m.e_none, m.e_msaa4, m.e_fxaa, m.ripple_mean, m.ripple_percentile, m.floor_ripple_mean, m.floor_ripple_percentile, m.e_pane, m.e_pane_none, m.e_panel, m.e_panel_none, m.trail_1, m.trail_4, m.band_deviation,
                m.fade_distance[0], m.fade_distance[1], m.pair_ripple_percentile, m.history_resets, static_cast<unsigned long long>(m.aa_bytes));
    if (m.acutance >= 0) std::printf("    %s: acutance %.3f with the sharpening, %.3f without it; E with it %.3f\n", name, m.acutance, m.acutance_resolve, m.e_sharp);
}
void check_aa_reference(jage::rhi::Device& dev, rn::AaSceneKind kind, const std::vector<float>& frame) {
    const std::vector<std::uint8_t> bytes = rn::aa_reference_bytes(frame);
    const jage::rhi::Backend backend = dev.capabilities().backend;
    const std::string path = std::string(JAGE_RENDERER_REFS) + "/" + rn::aa_scene_reference_name(kind, backend);
    std::vector<std::uint8_t> ref;
    if (!jage::test::load_reference(path, bytes, ref, rn::owns_reference(backend))) return;
    const bool hardware_vs_software_still = kind == rn::AaSceneKind::Still && !dev.capabilities().software &&
                                            (backend == jage::rhi::Backend::D3D12 || backend == jage::rhi::Backend::Vulkan);
    if (!hardware_vs_software_still) {
        const std::size_t diff = jage::rhi::compare_reference(bytes, ref, 4);
        if (diff != 0) { std::printf("    %s: %zu bytes beyond four levels\n", path.c_str(), diff); jage::test::keep_actual(path, bytes); }
        JAGE_CHECK(diff == 0);
        return;
    }
    // D3D12 and Vulkan store WARP and lavapipe references; on `still`, hardware vs software mip/filter rounding flips a few alpha-clipped leaf-card samples (x 212..256, y 84..132) across 64 jitter phases.
    constexpr std::size_t kWidth = 320, kHeight = 180;
    JAGE_CHECK(bytes.size() == kWidth * kHeight * 4 && ref.size() == bytes.size());
    if (bytes.size() != kWidth * kHeight * 4 || ref.size() != bytes.size()) return;
    std::size_t outside_over4 = 0, leaf_over4 = 0, leaf_over24 = 0;
    int worst_leaf = 0, worst_outside = 0;
    for (std::size_t y = 0; y < kHeight; ++y) {
        for (std::size_t x = 0; x < kWidth; ++x) {
            const std::size_t i = (y * kWidth + x) * 4;
            const bool in_leaves = x >= 212 && x <= 256 && y >= 84 && y <= 132;
            for (std::size_t c = 0; c < 4; ++c) {
                const int d = std::abs(static_cast<int>(bytes[i + c]) - static_cast<int>(ref[i + c]));
                if (in_leaves) {
                    if (d > worst_leaf) worst_leaf = d;
                    if (d > 4) ++leaf_over4;
                    if (d > 24) ++leaf_over24;
                } else {
                    if (d > worst_outside) worst_outside = d;
                    if (d > 4) ++outside_over4;
                }
            }
        }
    }
    std::printf("    %s (hardware adapter against software reference): %zu leaf-card bytes >4 (max %d, >24: %zu), outside leaf cards %zu >4 (max %d)\n",
                path.c_str(), leaf_over4, worst_leaf, leaf_over24, outside_over4, worst_outside);
    if (outside_over4 != 0 || leaf_over24 != 0 || leaf_over4 > 80) jage::test::keep_actual(path, bytes);
    JAGE_CHECK(outside_over4 == 0 && leaf_over24 == 0 && leaf_over4 <= 80);
}
}  // namespace

// The `still` rows at high, with and without depth of field, and the frame's reference.
JAGE_TEST(taa_history, a_still_scene_converges_to_the_supersampled_picture) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    rn::AaRun run;
    rn::AaMeasure m, dof;
    JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, m, error));
    run.options.dof = true; run.compare_methods = false;
    JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, dof, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    print_measure("still, high", m);
    print_measure("still --dof, high", dof);
    JAGE_CHECK(m.e_temporal <= 0.70 * m.e_none && m.e_temporal <= m.e_msaa4 && m.e_temporal <= 0.75 * m.e_fxaa);
    JAGE_CHECK(m.ripple_mean <= 2.0 * m.floor_ripple_mean && m.ripple_percentile <= 2.0 * m.floor_ripple_percentile);
    JAGE_CHECK(m.e_pane <= 0.6 * m.e_pane_none);
    JAGE_CHECK(m.fade_distance[0] <= 8.0 && m.fade_distance[1] <= 8.0 && m.pair_ripple_percentile <= 6.0);
    JAGE_CHECK(dof.e_temporal <= 0.6 * dof.e_none && dof.ripple_mean <= 2.0 * dof.floor_ripple_mean && dof.ripple_percentile <= 2.0 * dof.floor_ripple_percentile);
    JAGE_CHECK(dof.e_pane <= 0.6 * dof.e_pane_none);
    JAGE_CHECK(m.history_resets == 1 && m.aa_bytes == 320ull * 180ull * 42ull);
    // the sharpening at its default gives back what the accumulation took and no more: edges within 2 percent, their squares within 4
    JAGE_CHECK(m.acutance >= 0.96 && m.acutance <= 1.04);
    check_aa_reference(*g.dev, rn::AaSceneKind::Still, m.frame_64);
}

// The three `edge` rows at high, and frame 24's reference.
JAGE_TEST(taa_history, a_moving_edge_leaves_no_trail_beyond_its_bound) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Edge;
    rn::AaMeasure m, dof, blur;
    JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, m, error));
    run.options.dof = true;
    JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, dof, error));
    run.options.dof = false; run.options.motion_blur = true;
    JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, blur, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    print_measure("edge, high", m);
    print_measure("edge --dof, high", dof);
    print_measure("edge --motion-blur, high", blur);
    JAGE_CHECK(m.trail_1 <= 4.0 && m.trail_4 <= 1.0);
    JAGE_CHECK(dof.trail_4 <= 1.5);
    JAGE_CHECK(blur.band_deviation >= 0 && blur.band_deviation <= 1.0);
    check_aa_reference(*g.dev, rn::AaSceneKind::Edge, m.frame_24);
}

JAGE_TEST(taa_history, a_view_override_changes_focus_and_cuts_once) {
    Gpu g;
    if (!g.start() || rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    rn::Renderer renderer(*g.dev);
    JAGE_CHECK(renderer.init(error));
    ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Edge, rn::AaSceneOptions{}, 320, 180, scene, error));
    auto settings = rn::aa_scene_settings(320, 180);
    settings.aa_method = rn::AaMethod::Temporal;
    std::vector<float> pixels;
    for (std::uint32_t frame = 1; frame <= 3; ++frame) {
        rn::step_aa_scene(world, scene, frame);
        JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error));
    }
    const auto resets = renderer.stats().history_resets;
    const auto lens = world.get_read<rn::Camera>(scene.camera)->fov;
    const auto focus = renderer.post_settings().depth_of_field.focus_distance.value;
    renderer.set_presentation_source([](const ecs::World&) {
        rn::Renderer::PresentedFrame frame;
        frame.view = [](const ecs::World&, const rn::ExtractedCamera&, float, bool, bool) {
            rn::ViewOverride view;
            view.active = view.cut = true;
            view.focus_distance = 13;
            view.focus_weight = 0.5f;
            view.fov = 53;
            view.position.z = 4;
            return view;
        };
        return frame;
    });
    JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error));
    JAGE_CHECK(!renderer.stats().history_valid && renderer.stats().history_resets == resets + 1);
    const double half_way = 2 / (1.0 / 13 + 1 / static_cast<double>(focus));  // half the view's focus, half the volume's
    JAGE_CHECK(std::abs(static_cast<double>(renderer.post_settings().depth_of_field.focus_distance.value) - half_way) < 1e-3 && renderer.frame_camera_position().z == 4);
    JAGE_CHECK(world.get_read<rn::Camera>(scene.camera)->fov == lens);
    renderer.set_presentation_source({});
    JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error));
    JAGE_CHECK(renderer.stats().history_valid && renderer.stats().history_resets == resets + 1);
    JAGE_CHECK(renderer.post_settings().depth_of_field.focus_distance.value == focus);
}

// A raised epoch on the frame camera is cut_camera(): the same bytes, one reset, and the occlusion's cut in the same frame.
JAGE_TEST(taa_history, a_raised_history_epoch_is_a_camera_cut) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    std::vector<float> cut[3], weight;
    std::uint32_t resets[2] = {0, 0};
    bool occlusion_cut[2][2] = {{false, false}, {false, false}};
    const bool occlusion = rn::occlusion_capable(g.dev->capabilities());
    for (int k = 0; k < 3; ++k) {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Edge, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        s.occlusion = occlusion ? rn::Occlusion::On : rn::Occlusion::Off;
        // run 2 is a fresh renderer's first frame at the same pose
        for (std::uint32_t f = k == 2 ? 13 : 1; f <= 13; ++f) {
            rn::step_aa_scene(world, scene, f);
            if (f == 13 && k == 0) { world.get<rn::Camera>(scene.camera)->history_epoch = 5; world.advance_tick(); }
            if (f == 13 && k == 1) r.cut_camera();
            JAGE_CHECK(r.render_to_float(world, s, cut[k], error));
        }
        if (k == 2) continue;
        JAGE_CHECK(r.stats().camera_cuts == 1);
        resets[k] = r.stats().history_resets;
        occlusion_cut[k][0] = r.stats().occlusion_cut;
        JAGE_CHECK(!r.stats().history_valid && r.stats().jitter_phase == 0);
        // the frame after it reads its history again, and its weight view is the count of one frame
        s.debug_view = rn::kHistoryWeightDebugView;
        rn::step_aa_scene(world, scene, 14);
        JAGE_CHECK(r.render_to_float(world, s, weight, error));
        occlusion_cut[k][1] = r.stats().occlusion_cut;
        JAGE_CHECK(r.stats().history_valid && r.stats().history_resets == resets[k]);
        float most = 0;
        for (std::size_t i = 0; i < weight.size(); i += 4) most = std::max(most, weight[i]);
        JAGE_CHECK(most <= 0.5f + 0.002f);
    }
    std::printf("    resets after a raised epoch %u, after cut_camera() %u; the occlusion's cut in that frame %d and %d, in the next %d and %d\n", resets[0], resets[1], occlusion_cut[0][0] ? 1 : 0, occlusion_cut[1][0] ? 1 : 0,
                occlusion_cut[0][1] ? 1 : 0, occlusion_cut[1][1] ? 1 : 0);
    JAGE_CHECK(resets[0] == 2 && resets[1] == 2);
    JAGE_CHECK(!cut[0].empty() && cut[0].size() == cut[1].size() && std::memcmp(cut[0].data(), cut[1].data(), cut[0].size() * sizeof(float)) == 0);
    JAGE_CHECK(cut[0].size() == cut[2].size() && std::memcmp(cut[0].data(), cut[2].data(), cut[0].size() * sizeof(float)) == 0);
    if (occlusion) JAGE_CHECK(occlusion_cut[0][0] && occlusion_cut[1][0] && !occlusion_cut[0][1] && !occlusion_cut[1][1]);
    // a reference_offset frame between cut_camera() and the next frame leaves the cut pending, and one after the cut frame is no cut of its own
    {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Edge, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        s.occlusion = occlusion ? rn::Occlusion::On : rn::Occlusion::Off;
        rn::RenderSettings reference = s;
        reference.reference_offset = true;
        reference.reference_offset_pixels[0] = 0.25f; reference.reference_offset_pixels[1] = -0.25f;
        std::vector<float> px, offset;
        for (std::uint32_t f = 1; f <= 12; ++f) { rn::step_aa_scene(world, scene, f); JAGE_CHECK(r.render_to_float(world, s, px, error)); }
        // the reference frames' own occlusion entry starts here, so that no later one is its first
        JAGE_CHECK(r.render_to_float(world, reference, offset, error));
        r.cut_camera();
        JAGE_CHECK(r.render_to_float(world, reference, offset, error));
        const std::uint32_t resets_before = r.stats().history_resets;
        const bool cut_before = r.stats().occlusion_cut;
        rn::step_aa_scene(world, scene, 13);
        JAGE_CHECK(r.render_to_float(world, s, px, error));
        const std::uint32_t resets_at = r.stats().history_resets;
        const bool cut_at = r.stats().occlusion_cut, valid_at = r.stats().history_valid;
        JAGE_CHECK(r.render_to_float(world, reference, offset, error));
        const bool cut_after = r.stats().occlusion_cut;
        const std::uint32_t resets_after = r.stats().history_resets;
        std::printf("    a reference frame after cut_camera(): resets %u, the occlusion's cut %d; the next frame: resets %u, cut %d; a reference frame after it: resets %u, cut %d\n", resets_before, cut_before ? 1 : 0, resets_at, cut_at ? 1 : 0,
                    resets_after, cut_after ? 1 : 0);
        // a reference frame draws without the method and counts no reset of its own
        JAGE_CHECK(resets_before == 0 && resets_at == 2 && !valid_at && resets_after == 0);
        JAGE_CHECK(px.size() == cut[1].size() && std::memcmp(px.data(), cut[1].data(), px.size() * sizeof(float)) == 0);
        if (occlusion) JAGE_CHECK(!cut_before && cut_at && !cut_after);
    }
}

// The panned scene twice from fresh renderers, with the job system at its default width and at one worker: every frame's bytes are equal.
JAGE_TEST(taa_history, two_runs_of_the_same_frames_are_byte_equal) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    std::vector<std::vector<float>> runs[3];
    unsigned workers[3] = {0, 0, 0};
    for (int k = 0; k < 3; ++k) {
        if (k == 2) { jage::jobs::stop(); jage::jobs::start(1); }
        workers[k] = jage::jobs::worker_count();
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Pan, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        runs[k].resize(24);
        for (std::uint32_t f = 1; f <= 24; ++f) { rn::step_aa_scene(world, scene, f); rn::draw_aa_scene(r, scene); JAGE_CHECK(r.render_to_float(world, s, runs[k][f - 1], error)); }
    }
    std::size_t differing[2] = {0, 0};
    for (int k = 1; k < 3; ++k)
        for (std::size_t f = 0; f < 24; ++f)
            if (runs[k][f].size() != runs[0][f].size() || runs[0][f].empty() || std::memcmp(runs[k][f].data(), runs[0][f].data(), runs[0][f].size() * sizeof(float)) != 0) ++differing[k - 1];
    std::printf("    24 frames of pan: %zu differ between two runs at %u workers, %zu between %u workers and %u\n", differing[0], workers[0], differing[1], workers[0], workers[2]);
    JAGE_CHECK(workers[2] == 1 && differing[0] == 0 && differing[1] == 0);
}

// More reference frames than frames in flight between two frames of the method: its history stands, and the next frames are those of a run without them.
JAGE_TEST(taa_history, reference_frames_let_no_history_go) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    std::vector<std::vector<float>> runs[2];
    std::uint32_t resets[2] = {0, 0};
    bool valid[2] = {false, false};
    for (int k = 0; k < 2; ++k) {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Pan, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        runs[k].resize(3);
        std::vector<float> judged;
        for (std::uint32_t f = 1; f <= 8; ++f) {
            rn::step_aa_scene(world, scene, f);
            rn::draw_aa_scene(r, scene);
            JAGE_CHECK(r.render_to_float(world, s, f < 6 ? judged : runs[k][f - 6], error));
            if (f == 6) valid[k] = r.stats().history_valid;
            if (k == 0 || f != 5) continue;
            rn::RenderSettings ref = s;
            ref.reference_offset = true;
            ref.reference_offset_pixels[0] = 0.4f;
            ref.reference_offset_pixels[1] = -0.3f;
            for (std::uint32_t n = 0; n < g.dev->frames_in_flight() + 2; ++n) JAGE_CHECK(r.render_to_float(world, ref, judged, error));
        }
        resets[k] = r.stats().history_resets;
    }
    std::size_t differing = 0;
    for (std::size_t f = 0; f < 3; ++f)
        if (runs[0][f].empty() || runs[1][f].size() != runs[0][f].size() || std::memcmp(runs[1][f].data(), runs[0][f].data(), runs[0][f].size() * sizeof(float)) != 0) ++differing;
    std::printf("    %u reference frames after frame 5: the history of frame 6 valid %d, resets %u against %u without them, %zu of the next 3 frames differ\n", g.dev->frames_in_flight() + 2, valid[1] ? 1 : 0, resets[1], resets[0], differing);
    JAGE_CHECK(valid[0] && valid[1] && resets[0] == resets[1] && differing == 0);
}

// A change of the render scale in a running sequence is a size change: one reset, and 48 frames on the bytes of a fresh run at that scale.
JAGE_TEST(taa_history, a_render_scale_change_is_one_reset_and_converges_as_a_fresh_run) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    std::vector<float> frames[2];
    std::uint32_t resets[2] = {0, 0};
    std::uint64_t bytes[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Still, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        s.render_scale_filter = rn::RenderScaleFilter::Bilinear;
        // run 0 draws 20 frames at full size before the change
        if (k == 0) for (std::uint32_t f = 1; f <= 20; ++f) { rn::draw_aa_scene(r, scene); JAGE_CHECK(r.render_to_float(world, s, frames[k], error)); }
        const std::uint32_t before = r.stats().history_resets;
        s.render_scale = 0.75f;
        for (std::uint32_t f = 1; f <= 48; ++f) {
            rn::draw_aa_scene(r, scene);
            JAGE_CHECK(r.render_to_float(world, s, frames[k], error));
            if (f == 1) JAGE_CHECK(!r.stats().history_valid && r.stats().jitter_phase == 0);
        }
        resets[k] = r.stats().history_resets - before;
        bytes[k] = r.stats().aa_bytes;
    }
    double most = 0;
    for (std::size_t i = 0; i < frames[0].size() && i < frames[1].size(); ++i) if ((i & 3u) != 3u) most = std::max(most, std::fabs(rn::aa_level(static_cast<double>(frames[0][i])) - rn::aa_level(static_cast<double>(frames[1][i]))));
    std::printf("    resets at the change %u (a fresh run's first frame %u), %llu bytes of histories at 240 x 135; 48 frames on the frames differ by at most %.3f levels\n", resets[0], resets[1], static_cast<unsigned long long>(bytes[0]), most);
    JAGE_CHECK(resets[0] == 1 && resets[1] == 1 && bytes[0] == 240ull * 135ull * 42ull && bytes[1] == bytes[0]);
    JAGE_CHECK(!frames[0].empty() && frames[0].size() == frames[1].size() && std::memcmp(frames[0].data(), frames[1].data(), frames[0].size() * sizeof(float)) == 0);
}

// The reset list of manual 15, "The resolve": each event starts the history again on its own frame, counted once, at phase 0.
JAGE_TEST(taa_history, each_reset_event_restarts_the_history_once) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene ps;
    std::string error;
    JAGE_CHECK(ps.build(*g.dev, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::RenderSettings s = plain_settings();
    s.aa_method = rn::AaMethod::Temporal;
    std::vector<std::uint8_t> img;
    std::uint32_t resets = 0;
    bool ok = true;
    ecs::World* shown = &ps.world;
    const auto frame = [&](const char* what, bool reset) {
        JAGE_CHECK(ps.r->render_to_image(*shown, s, img, error));
        const rn::RenderStats& st = ps.r->stats();
        if (reset) ++resets;
        const bool holds = st.aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal) && st.history_resets == resets && st.history_valid == !reset && (!reset || st.jitter_phase == 0);
        if (!holds) std::printf("    %s: method %u, resets %u (expected %u), valid %d, phase %u\n", what, st.aa_method, st.history_resets, resets, st.history_valid ? 1 : 0, st.jitter_phase);
        ok = ok && holds;
    };
    frame("the first frame", true);
    for (int k = 0; k < 3; ++k) frame("a following frame", false);
    JAGE_CHECK(ps.r->stats().jitter_phase == 3 && ps.r->stats().aa_bytes == 160ull * 90ull * 42ull);
    ps.r->reset_history();
    frame("reset_history", true);
    frame("after reset_history", false);
    ps.r->cut_camera();
    frame("cut_camera", true);
    frame("after cut_camera", false);
    ps.world.get<rn::Camera>(ps.camera)->history_epoch = 7;
    ps.world.advance_tick();
    frame("history_epoch", true);
    frame("after history_epoch", false);
    s.width = 200; s.height = 100;
    frame("another size", true);
    JAGE_CHECK(ps.r->stats().aa_bytes == 200ull * 100ull * 42ull);
    frame("after another size", false);
    s.aa_temporal_quality = rn::AaTemporalQuality::Low;
    frame("another quality", true);
    JAGE_CHECK(ps.r->stats().aa_bytes == 200ull * 100ull * 34ull);
    frame("after another quality", false);
    ps.world.get<rn::Camera>(ps.camera)->orthographic = true;
    ps.world.advance_tick();
    frame("another projection kind", true);
    frame("after another projection kind", false);
    // a frame without the method between two with it is a skipped frame
    s.aa_method = rn::AaMethod::None;
    JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
    JAGE_CHECK(ps.r->stats().aa_method == 0 && !ps.r->stats().history_valid && ps.r->stats().jitter_phase == 0);
    s.aa_method = rn::AaMethod::Temporal;
    frame("a skipped frame", true);
    frame("after a skipped frame", false);
    // another world with the same camera: its kind and epoch are the first world's, so the switch alone resets
    ecs::World second;
    ecs::Entity second_sun;
    const ecs::Entity second_camera = PlainScene::fill(second, second_sun);
    second.get<rn::Camera>(second_camera)->orthographic = true;
    second.get<rn::Camera>(second_camera)->history_epoch = 7;
    second.advance_tick();
    const std::uint64_t switches = ps.r->world_switches();
    shown = &second;
    frame("another world", true);
    JAGE_CHECK(ps.r->world_switches() == switches + 1);
    frame("after another world", false);
    shown = &ps.world;
    std::printf("    %u resets over the list, each on its own frame at phase 0; %llu bytes at 200 x 100 low\n", resets, static_cast<unsigned long long>(ps.r->stats().aa_bytes));
    JAGE_CHECK(ok && resets == 9);
    // the histories leave with the method: frames_in_flight frames without it and the bytes are 0
    s.aa_method = rn::AaMethod::None;
    for (std::uint32_t k = 0; k < g.dev->frames_in_flight() + 2; ++k) JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
    JAGE_CHECK(ps.r->stats().aa_bytes == 0);
    JAGE_CHECK(ps.r->still_frames() == 1);
    s.aa_method = rn::AaMethod::Temporal;
    JAGE_CHECK(ps.r->render_to_image(ps.world, s, img, error));
    JAGE_CHECK(ps.r->still_frames() == 8);
}

// The post order of manual 15: the resolve after depth of field and before motion blur; views 25 and 26 show the lit frame without the method.
JAGE_TEST(taa_history, the_resolve_runs_between_depth_of_field_and_motion_blur_and_two_runs_are_byte_equal) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    std::vector<float> runs[2], weight, reason, lit, lit_view;
    for (int k = 0; k < 2; ++k) {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        rn::AaSceneOptions o;
        o.dof = true; o.motion_blur = true;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Edge, o, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        for (std::uint32_t f = 1; f <= 12; ++f) { rn::step_aa_scene(world, scene, f); JAGE_CHECK(r.render_to_float(world, s, runs[k], error)); }
        if (k == 1) continue;
        const std::vector<std::string> names = r.post_pass_names();
        const auto at = [&](std::string_view n) { return std::find(names.begin(), names.end(), n) - names.begin(); };
        std::printf("    post passes:");
        for (const std::string& n : names) std::printf(" %s", n.c_str());
        std::printf("\n");
        JAGE_CHECK(at("aa-temporal") < static_cast<std::ptrdiff_t>(names.size()) && at("dof-composite") < at("aa-temporal") && at("aa-temporal") < at("motion-blur"));
        // view 25 after 12 frames at rest: 1 - 1/13 away from the bar, and no pixel above it
        s.debug_view = rn::kHistoryWeightDebugView;
        rn::step_aa_scene(world, scene, 13);
        JAGE_CHECK(r.render_to_float(world, s, weight, error));
        s.debug_view = rn::kHistoryRejectionDebugView;
        rn::step_aa_scene(world, scene, 14);
        JAGE_CHECK(r.render_to_float(world, s, reason, error));
        const std::size_t corner = (static_cast<std::size_t>(20) * 320 + 300) * 4;
        float most = 0;
        for (std::size_t i = 0; i < weight.size(); i += 4) most = std::max(most, weight[i]);
        std::size_t rejected = 0;
        for (std::size_t i = 0; i < reason.size(); i += 4) if (reason[i] > 0.5f || reason[i + 1] > 0.5f) ++rejected;
        std::printf("    history weight away from the bar %.4f (12/13 is %.4f), the most %.4f; %zu pixels with a rejection in view 26, the corner's %.2f %.2f %.2f\n", static_cast<double>(weight[corner]), 12.0 / 13.0, static_cast<double>(most), rejected,
                    static_cast<double>(reason[corner]), static_cast<double>(reason[corner + 1]), static_cast<double>(reason[corner + 2]));
        JAGE_CHECK(std::fabs(weight[corner] - 12.0f / 13.0f) < 0.002f && most <= 12.0f / 13.0f + 0.002f);
        JAGE_CHECK(rejected > 0 && rejected < 320 * 180 / 8 && reason[corner] == 0.0f && reason[corner + 1] == 0.0f);
        // without the method both views are the lit frame
        s.aa_method = rn::AaMethod::None;
        s.debug_view = 0;
        JAGE_CHECK(r.render_to_float(world, s, lit, error));
        s.debug_view = rn::kHistoryWeightDebugView;
        JAGE_CHECK(r.render_to_float(world, s, lit_view, error));
        JAGE_CHECK(lit == lit_view);
    }
    JAGE_CHECK(!runs[0].empty() && runs[0].size() == runs[1].size() && std::memcmp(runs[0].data(), runs[1].data(), runs[0].size() * sizeof(float)) == 0);
    bool finite = true;
    for (const float v : runs[0]) finite = finite && std::isfinite(v);
    JAGE_CHECK(finite);
}

namespace {
// The plain scene with two unlit cubes on the ground before the boxes: one writes no number, one a value above the half float's range;
// `guarded`: the two values the guard makes of them, black and the largest half float.
struct EmitterScene : PlainScene {
    ecs::Entity emitters[2];
    bool add_emitters(std::string& error, bool guarded = false) {
        rn::GpuMaterial none, over;
        none.flags |= rn::kUnlit; over.flags |= rn::kUnlit;
        for (int c = 0; c < 3; ++c) { none.base_color[c] = guarded ? 0.0f : std::numeric_limits<float>::quiet_NaN(); over.base_color[c] = 0.0f; }
        // one saturated channel: its luminance leaves the expansion the room to pass the largest half
        over.base_color[0] = guarded ? 65504.0f : 1e9f;
        r->bind_material(0x7AA0013, r->materials().add("taa/no-number", none, "Unlit", false, false));
        r->bind_material(0x7AA0014, r->materials().add("taa/over-range", over, "Unlit", false, false));
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        for (std::uint32_t k = 0; k < 2; ++k) {
            emitters[k] = world.create(types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(emitters[k]);
            t->position = {k == 0 ? -1.0f : 1.0f, 0.25f, 3.0f};
            t->scale = {0.5f, 0.5f, 0.5f};
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(emitters[k]);
            mr->mesh.id = 0x7AA0001;
            mr->material.id = 0x7AA0013 + k;
        }
        world.advance_tick();
        if (!world.alive(emitters[0])) { error = "the emitters were not made"; return false; }
        return true;
    }
    void remove_emitters() {
        for (const ecs::Entity e : emitters) world.get<jage::scene::Transform>(e)->position = {0, -500, 500};
        world.advance_tick();
    }
};
bool all_finite(const std::vector<float>& px) {
    for (const float v : px) if (!std::isfinite(v) || v > 65504.0f) return false;
    return true;
}
}  // namespace

// Step 8 of the resolve: a pixel that is no number or above the half float's range is in no later frame's history as such, and nothing spreads from it.
JAGE_TEST(taa_history, a_nan_pixel_leaves_the_history_after_one_frame) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    rn::RenderSettings s = plain_settings();
    // what the emitters write, in a frame without the method
    std::vector<std::uint8_t> footprint;
    std::size_t no_number = 0, over_range = 0;
    {
        EmitterScene es;
        JAGE_CHECK(es.build(*g.dev, error) && es.add_emitters(error));
        std::vector<float> px;
        JAGE_CHECK(es.r->render_to_float(es.world, s, px, error));
        footprint.assign(px.size() / 4, 0);
        for (std::size_t i = 0; i < px.size(); i += 4) {
            const bool nan = std::isnan(px[i]), over = !nan && (std::isinf(px[i]) || px[i] >= 65504.0f);
            no_number += nan ? 1u : 0u; over_range += over ? 1u : 0u;
            if (nan || over) footprint[i / 4] = 1;
        }
    }
    std::printf("    without the method the emitters write %zu pixels that are no number and %zu above the half float's range\n", no_number, over_range);
    JAGE_CHECK(no_number >= 20 && over_range >= 20);
    // the emitters' pixels and two around them
    std::vector<std::uint8_t> near(footprint.size(), 0);
    for (std::uint32_t y = 0; y < s.height; ++y) for (std::uint32_t x = 0; x < s.width; ++x) {
        if (footprint[static_cast<std::size_t>(y) * s.width + x] == 0) continue;
        for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) {
            const int nx = static_cast<int>(x) + dx, ny = static_cast<int>(y) + dy;
            if (nx >= 0 && ny >= 0 && nx < static_cast<int>(s.width) && ny < static_cast<int>(s.height)) near[static_cast<std::size_t>(ny) * s.width + static_cast<std::size_t>(nx)] = 1;
        }
    }
    std::vector<float> plain;
    {
        EmitterScene es;
        JAGE_CHECK(es.build(*g.dev, error) && es.r->render_to_float(es.world, s, plain, error));
    }
    s.aa_method = rn::AaMethod::Temporal;
    for (const rn::AaTemporalQuality quality : {rn::AaTemporalQuality::High, rn::AaTemporalQuality::Low}) {
        s.aa_temporal_quality = quality;
        EmitterScene clean, dirty, black_and_largest;
        JAGE_CHECK(clean.build(*g.dev, error) && dirty.build(*g.dev, error) && dirty.add_emitters(error) && black_and_largest.build(*g.dev, error) && black_and_largest.add_emitters(error, true));
        std::vector<float> a, b, c_frame;
        std::size_t bad_frames = 0, unequal_frames = 0;
        double inside[2] = {0, 0}, outside[2] = {0, 0}, unfiltered = 0;
        for (std::uint32_t f = 1; f <= 16; ++f) {
            if (f == 9) { dirty.remove_emitters(); black_and_largest.remove_emitters(); }
            JAGE_CHECK(clean.r->render_to_float(clean.world, s, a, error) && dirty.r->render_to_float(dirty.world, s, b, error) && black_and_largest.r->render_to_float(black_and_largest.world, s, c_frame, error));
            if (!all_finite(b)) ++bad_frames;
            if (b.size() != c_frame.size() || std::memcmp(b.data(), c_frame.data(), b.size() * sizeof(float)) != 0) ++unequal_frames;
            if (f != 9 && f != 16) continue;
            double sum = 0, most = 0;
            std::size_t n = 0;
            for (std::size_t i = 0; i < a.size(); i += 4) {
                double d = 0;
                for (std::size_t c = 0; c < 3; ++c) d += std::isfinite(b[i + c]) ? std::fabs(rn::aa_level(static_cast<double>(a[i + c])) - rn::aa_level(static_cast<double>(b[i + c]))) : 255.0;
                d /= 3.0;
                if (footprint[i / 4] != 0) { sum += d; ++n; }
                else if (near[i / 4] == 0) most = std::max(most, d);
            }
            inside[f == 9 ? 0 : 1] = n != 0 ? sum / static_cast<double>(n) : 0.0;
            outside[f == 9 ? 0 : 1] = most;
            if (f != 9) continue;
            // the same pixels of a frame without the method: what a history that starts again shows there
            double plain_sum = 0;
            for (std::size_t i = 0; i < a.size() && i < plain.size(); i += 4) {
                if (footprint[i / 4] == 0) continue;
                for (std::size_t c = 0; c < 3; ++c) plain_sum += std::fabs(rn::aa_level(static_cast<double>(a[i + c])) - rn::aa_level(static_cast<double>(plain[i + c]))) / 3.0;
            }
            unfiltered = n != 0 ? plain_sum / static_cast<double>(n) : 0.0;
        }
        std::printf("    %s: %zu of 16 frames hold a value that is not finite or above 65504, %zu differ from the run whose cubes write 0 and 65504; where the cubes stood the frame after them is %.3f levels from a run without them (a frame without the method %.3f; 8 frames on %.3f), elsewhere at most %.3f (%.3f)\n",
                    quality == rn::AaTemporalQuality::High ? "high" : "low", bad_frames, unequal_frames, inside[0], unfiltered, inside[1], outside[0], outside[1]);
        // the guard makes black and the largest half of them and nothing else: every frame is the frame of such cubes, and nothing beside them moves
        JAGE_CHECK(bad_frames == 0 && unequal_frames == 0);
        JAGE_CHECK(inside[1] <= inside[0] && outside[0] <= 1.0 && outside[1] <= 1.0);
    }
}

// The history is brought to the frame's pre-exposure: a stop less EV100 between frames 48 and 49 leaves frame 49 that of a run at the new exposure.
JAGE_TEST(taa_history, a_pre_exposure_change_leaves_no_step) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    for (const bool floor_run : {false, true}) {
        std::vector<float> frames[2];
        float ratio = 0;
        for (int k = 0; k < 2; ++k) {
            rn::Renderer r(*g.dev);
            JAGE_CHECK(r.init(error));
            ecs::World world;
            rn::AaScene scene;
            JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Still, rn::AaSceneOptions{}, 320, 180, scene, error));
            rn::RenderSettings s = rn::aa_scene_settings(320, 180);
            s.aa_method = rn::AaMethod::Temporal;
            s.aa_temporal_floor = floor_run;
            rn::Camera* cam = world.get<rn::Camera>(scene.camera);
            cam->exposure_mode = rn::ExposureMode::Fixed;
            // run 0 falls by a stop at frame 49, run 1 is at the new exposure from its first frame
            cam->ev100 = k == 0 ? 15.0f : 14.0f;
            world.advance_tick();
            for (std::uint32_t f = 1; f <= 49; ++f) {
                if (f == 49 && k == 0) {
                    const float before = r.frame_pre_exposure();
                    world.get<rn::Camera>(scene.camera)->ev100 = 14.0f;
                    world.advance_tick();
                    rn::draw_aa_scene(r, scene);
                    JAGE_CHECK(r.render_to_float(world, s, frames[k], error));
                    ratio = r.frame_pre_exposure() / before;
                    continue;
                }
                rn::draw_aa_scene(r, scene);
                JAGE_CHECK(r.render_to_float(world, s, frames[k], error));
            }
            JAGE_CHECK(r.stats().history_valid && r.stats().history_resets == 1 && r.stats().jitter_phase == 0);
        }
        double most = 0, sum = 0;
        std::size_t above = 0;
        for (std::size_t i = 0; i < frames[0].size() && i < frames[1].size(); i += 4) {
            double d = 0;
            for (std::size_t c = 0; c < 3; ++c) d = std::max(d, std::fabs(rn::aa_level(static_cast<double>(frames[0][i + c])) - rn::aa_level(static_cast<double>(frames[1][i + c]))));
            most = std::max(most, d); sum += d;
            if (d > 1.0) ++above;
        }
        const double mean = frames[0].empty() ? 0.0 : sum / static_cast<double>(frames[0].size() / 4);
        std::printf("    %s: the pre-exposure rose by %.2f at frame 49; that frame against frame 49 of a run at the new exposure: mean %.4f levels, the most %.3f, %zu pixels above one level\n", floor_run ? "without clip and rejections" : "the resolve",
                    static_cast<double>(ratio), mean, most, above);
        JAGE_CHECK(ratio == 2.0f && !frames[0].empty() && frames[0].size() == frames[1].size());
        JAGE_CHECK(most <= 1.0);
    }
}

// Under the still pane at 0.25 the count reaches its cap and the history keeps 0.73 of the pixel; a draw at 0.9 restarts the count.
JAGE_TEST(taa_history, a_steady_reactive_surface_keeps_its_count) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    JAGE_CHECK(r.init(error));
    ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Still, rn::AaSceneOptions{}, 320, 180, scene, error));
    // a blended quad at alpha 0.9, 3 m before the eye and off the frame until it is shown
    rn::GpuMaterial streak;
    streak.sampler = r.textures().sampler();
    streak.flags |= rn::kUnlit | rn::kTransparent;
    streak.base_color[3] = 0.9f;
    streak.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, false, rn::RenderFace::Front));
    r.bind_mesh(0x7AC0001, r.meshes().add_primitive("taa/streak", rn::make_cube(1)));
    r.bind_material(0x7AC0002, r.materials().add("taa/streak", streak, "Unlit", true, false));
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    const ecs::Entity quad = world.create(types);
    const jage::schema::Vec3 shown{0.5f, 1.6f, -3.0f}, hidden{0.5f, -400.0f, -3.0f};
    world.get<jage::scene::Transform>(quad)->position = hidden;
    world.get<jage::scene::Transform>(quad)->scale = {0.3f, 0.3f, 0.01f};
    world.get<rn::MeshRenderer>(quad)->mesh.id = 0x7AC0001;
    world.get<rn::MeshRenderer>(quad)->material.id = 0x7AC0002;
    world.advance_tick();
    rn::RenderSettings s = rn::aa_scene_settings(320, 180);
    s.aa_method = rn::AaMethod::Temporal;
    std::vector<float> px;
    const auto frame = [&](std::uint32_t view) {
        s.debug_view = view;
        rn::draw_aa_scene(r, scene);
        JAGE_CHECK(r.render_to_float(world, s, px, error));
    };
    // the history's share over the pane, two pixels inside its rectangle
    const auto pane_weight = [&](double& least, double& most) {
        least = 1e9; most = 0;
        for (std::uint32_t y = scene.pane.y0 + 2; y + 2 < scene.pane.y1; ++y) for (std::uint32_t x = scene.pane.x0 + 2; x + 2 < scene.pane.x1; ++x) {
            const double v = static_cast<double>(px[(static_cast<std::size_t>(y) * 320 + x) * 4]);
            least = std::min(least, v); most = std::max(most, v);
        }
    };
    const double full = 1.0 - (1.0 / 32.0 + 31.0 / 32.0 * 0.25);
    double least[2] = {0, 0}, most[2] = {0, 0};
    for (std::uint32_t f = 1; f <= 47; ++f) frame(0);
    frame(rn::kHistoryWeightDebugView);
    pane_weight(least[0], most[0]);
    r.reset_history();
    for (std::uint32_t f = 1; f <= 47; ++f) frame(0);
    JAGE_CHECK(r.stats().history_resets == 2);
    frame(rn::kHistoryWeightDebugView);
    pane_weight(least[1], most[1]);
    std::printf("    the history's share under the pane at frame 48: %.4f to %.4f, 48 frames after reset_history() %.4f to %.4f (a full count gives %.4f)\n", least[0], most[0], least[1], most[1], full);
    JAGE_CHECK(scene.pane.x1 > scene.pane.x0 + 8 && scene.pane.y1 > scene.pane.y0 + 8);
    for (int k = 0; k < 2; ++k) JAGE_CHECK(std::fabs(least[k] - full) <= 0.005 && std::fabs(most[k] - full) <= 0.005);
    // the quad's middle: 9 x 9 pixels round (186, 90)
    const auto quad_weight = [&](double& low, double& high) {
        low = 1e9; high = 0;
        for (std::uint32_t y = 86; y <= 94; ++y) for (std::uint32_t x = 182; x <= 190; ++x) {
            const double v = static_cast<double>(px[(static_cast<std::size_t>(y) * 320 + x) * 4]);
            low = std::min(low, v); high = std::max(high, v);
        }
    };
    double before[2], under[2], after[2], later[2];
    frame(rn::kHistoryWeightDebugView);
    quad_weight(before[0], before[1]);
    world.get<jage::scene::Transform>(quad)->position = shown;
    world.advance_tick();
    frame(0);
    frame(rn::kHistoryWeightDebugView);
    quad_weight(under[0], under[1]);
    world.get<jage::scene::Transform>(quad)->position = hidden;
    world.advance_tick();
    frame(rn::kHistoryWeightDebugView);
    quad_weight(after[0], after[1]);
    frame(rn::kHistoryWeightDebugView);
    quad_weight(later[0], later[1]);
    std::printf("    the history's share where a draw at 0.9 passes: before it %.4f to %.4f, under it %.4f to %.4f, in the frame after it %.4f to %.4f, one frame on %.4f to %.4f\n", before[0], before[1], under[0], under[1], after[0], after[1],
                later[0], later[1]);
    JAGE_CHECK(before[0] >= 0.9 && under[1] <= 0.10 + 0.002 && after[1] == 0.0 && std::fabs(later[0] - 0.5) <= 0.002 && std::fabs(later[1] - 0.5) <= 0.002);
}

// A line 0.4 pixels wide before a blended ground at alpha 0.9, which alone would restart the count each frame, is as whole as before an opaque one, and gone soon after it is taken away.
JAGE_TEST(taa_history, a_line_thinner_than_a_pixel_stays_whole_before_a_reactive_ground) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    constexpr std::uint32_t kW = 320, kH = 180;
    constexpr double kSlope = 0.3;  // rows a column
    const double meters = 5.0 * std::tan(25.0 * 3.14159265358979 / 180.0) / (0.5 * kH);  // one pixel at the line's 5 m
    struct Reading { double rest, rest_mean, slide, slide_mean, gone[3]; };
    const auto read = [&](rn::AaTemporalQuality quality, bool blended, double width) {
        Reading out{1, 0, 1, 0, {1, 1, 1}};
        rn::Renderer r(*g.dev);
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::GpuMaterial wall, sea, rope;
        wall.flags |= rn::kUnlit;
        sea.flags |= rn::kUnlit | rn::kTransparent;
        rope.flags |= rn::kUnlit;
        for (int c = 0; c < 3; ++c) { wall.base_color[c] = sea.base_color[c] = 0.4f; rope.base_color[c] = 0.0f; }
        sea.base_color[3] = 0.9f;
        sea.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, false, rn::RenderFace::Front));
        r.bind_mesh(0x7AD0001, r.meshes().add_primitive("taa/line-cube", rn::make_cube(1)));
        r.bind_material(0x7AD0002, r.materials().add("taa/line-wall", wall, "Unlit", false, false));
        r.bind_material(0x7AD0003, r.materials().add("taa/line-sea", sea, "Unlit", true, false));
        r.bind_material(0x7AD0004, r.materials().add("taa/line-rope", rope, "Unlit", false, false));
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t material, jage::schema::Vec3 at, jage::schema::Vec3 scale) {
            const ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            world.get<jage::scene::Transform>(e)->scale = scale;
            world.get<rn::MeshRenderer>(e)->mesh.id = 0x7AD0001;
            world.get<rn::MeshRenderer>(e)->material.id = material;
            return e;
        };
        add(0x7AD0002, {0, 0, -10}, {60, 40, 0.2f});
        if (blended) add(0x7AD0003, {0, 0, -8}, {60, 40, 0.02f});
        const float thick = static_cast<float>(width * meters);
        const ecs::Entity line = add(0x7AD0004, {0, 0, -5}, {20, thick, thick});
        world.get<jage::scene::Transform>(line)->rotation = rn::quat_from_euler_degrees(0, 0, static_cast<float>(std::atan(kSlope) * 180.0 / 3.14159265358979));
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        rn::Camera* c = world.get<rn::Camera>(world.create(camera_types));
        c->fov = 50; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor;
        world.advance_tick();
        rn::RenderSettings s = rn::aa_scene_settings(kW, kH);
        s.aa_method = rn::AaMethod::Temporal;
        s.aa_temporal_quality = quality;
        std::vector<float> px;
        double rows_up = 0;
        // the columns whose line takes less than 0.3 of its true share from the ground, and the mean share, over the last eight frames
        const auto run = [&](std::uint32_t frames, double speed, double& broken, double& mean) {
            std::size_t low = 0, all = 0;
            double sum = 0;
            const std::uint32_t read_last = std::min(frames, 8u);
            for (std::uint32_t f = 0; f < frames; ++f) {
                if (speed != 0) {
                    rows_up += speed;
                    world.get<jage::scene::Transform>(line)->position.y = static_cast<float>(rows_up * meters);
                    world.advance_tick();
                }
                JAGE_CHECK(r.render_to_float(world, s, px, error));
                if (f + read_last < frames || px.size() < static_cast<std::size_t>(kW) * kH * 4) continue;
                for (std::uint32_t x = 20; x + 20 < kW; ++x) {
                    const int row = static_cast<int>(std::floor(0.5 * kH - rows_up - kSlope * (x + 0.5 - 0.5 * kW)));
                    const double ground = static_cast<double>(px[(static_cast<std::size_t>(row - 12) * kW + x) * 4]);
                    double taken = 0;
                    for (int y = row - 3; y <= row + 3; ++y) taken += 1.0 - static_cast<double>(px[(static_cast<std::size_t>(y) * kW + x) * 4]) / ground;
                    const double share = taken / (width * std::sqrt(1.0 + kSlope * kSlope));
                    low += share < 0.3 ? 1u : 0u; ++all; sum += share;
                }
            }
            broken = all == 0 ? 1.0 : static_cast<double>(low) / static_cast<double>(all);
            mean = all == 0 ? 0.0 : sum / static_cast<double>(all);
        };
        run(64, 0, out.rest, out.rest_mean);
        run(48, 0.23, out.slide, out.slide_mean);
        // 64 frames at rest, then the line is taken away: what is left of it in the first, the 8th and the 20th frame
        double unused = 0;
        run(64, 0, unused, unused);
        world.get<jage::scene::Transform>(line)->position.y = 400;
        world.advance_tick();
        run(1, 0, unused, out.gone[0]);
        run(6, 0, unused, unused);
        run(1, 0, unused, out.gone[1]);
        run(11, 0, unused, unused);
        run(1, 0, unused, out.gone[2]);
        std::printf("    %s, %s ground, %.1f pixels: broken at rest %.3f of the line (it takes %.2f of its true share), sliding 0.23 pixels a frame %.3f (%.2f); taken away, left of it after 1, 8 and 20 frames %.3f %.3f %.3f\n",
                    quality == rn::AaTemporalQuality::High ? "high" : "low", blended ? "blended" : "opaque", width, out.rest, out.rest_mean, out.slide, out.slide_mean, out.gone[0], out.gone[1], out.gone[2]);
        return out;
    };
    for (const rn::AaTemporalQuality quality : {rn::AaTemporalQuality::High, rn::AaTemporalQuality::Low}) {
        const Reading opaque = read(quality, false, 0.4), blended = read(quality, true, 0.4), bar = read(quality, true, 3.0);
        JAGE_CHECK(opaque.rest <= 0.05 && blended.rest <= 0.05 && std::fabs(blended.rest_mean - opaque.rest_mean) <= 0.1);
        if (quality == rn::AaTemporalQuality::High) JAGE_CHECK(blended.slide <= 0.05);
        JAGE_CHECK(std::fabs(blended.gone[2]) <= 0.05 && std::fabs(opaque.gone[2]) <= 0.3 && std::fabs(bar.gone[0]) <= 0.15);
    }
}

// A camera into a texture renders in the frame of a screen camera with the method: the screen camera's frames are those of a run without it, and the texture is drawn without jitter at its own samples.
JAGE_TEST(taa_history, a_target_camera_leaves_every_screen_cameras_history_alone) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    // run 0: the screen camera alone; run 1: with the camera into a texture; run 2: both without the method
    std::vector<std::vector<float>> frames[3];
    jage::assets::Image target[3];
    std::uint32_t resets[3] = {0, 0, 0}, samples[3] = {0, 0, 0}, screen_samples[3] = {0, 0, 0};
    std::size_t target_renders[3] = {0, 0, 0};
    bool valid[3] = {false, false, false};
    for (int k = 0; k < 3; ++k) {
        rn::Renderer r(*g.dev);
        JAGE_CHECK(r.init(error));
        ecs::World world;
        rn::AaScene scene;
        JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Edge, rn::AaSceneOptions{}, 320, 180, scene, error));
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.msaa = 4;
        s.aa_method = k == 2 ? rn::AaMethod::None : rn::AaMethod::Temporal;
        std::uint64_t texture = 0;
        ecs::Entity minimap;
        if (k != 0) {
            texture = r.create_render_texture("taa/minimap", 96, 54);
            JAGE_CHECK(texture != 0);
            const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
            minimap = world.create(types);
            *world.get<jage::scene::Transform>(minimap) = *world.get<jage::scene::Transform>(scene.camera);
            *world.get<rn::Camera>(minimap) = *world.get<rn::Camera>(scene.camera);
            world.get<rn::Camera>(minimap)->main = false;
            world.get<rn::Camera>(minimap)->target_texture.id = texture;
            world.advance_tick();
        }
        frames[k].resize(16);
        for (std::uint32_t f = 1; f <= 16; ++f) { rn::step_aa_scene(world, scene, f); JAGE_CHECK(r.render_to_float(world, s, frames[k][f - 1], error)); }
        resets[k] = r.stats().history_resets;
        valid[k] = r.stats().history_valid;
        screen_samples[k] = r.forward_samples(s, *world.get<rn::Camera>(scene.camera));
        if (k != 0) {
            target_renders[k] = r.take_rendered_cameras().size();
            samples[k] = r.forward_samples(s, *world.get<rn::Camera>(minimap));
            JAGE_CHECK(r.read_render_texture(texture, target[k]));
        }
    }
    std::size_t differing = 0;
    for (std::size_t f = 0; f < 16; ++f) if (frames[0][f].empty() || frames[0][f].size() != frames[1][f].size() || std::memcmp(frames[0][f].data(), frames[1][f].data(), frames[0][f].size() * sizeof(float)) != 0) ++differing;
    const bool same_target = !target[1].pixels.empty() && target[1].pixels == target[2].pixels;
    std::printf("    16 frames of edge with a camera into a texture beside the screen camera: %zu differ from the run without it, resets %u and %u, the texture rendered %zu times at %u samples (the screen camera at %u) and equals the one of a run without the method: %d\n",
                differing, resets[0], resets[1], target_renders[1], samples[1], screen_samples[1], same_target ? 1 : 0);
    JAGE_CHECK(differing == 0 && resets[0] == 1 && resets[1] == 1 && valid[0] && valid[1]);
    JAGE_CHECK(target_renders[1] >= 16 && samples[1] == samples[2] && samples[1] == jage::rhi::supported_samples(g.dev->capabilities(), 4) && screen_samples[1] == 1 && screen_samples[2] == samples[2]);
    JAGE_CHECK(same_target);
}

JAGE_TEST(taa_history, both_halves_of_a_split_screen_resolve_with_their_own_history) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene scene;
    std::string error;
    JAGE_CHECK(scene.build(*g.dev, error));
    rn::RenderSettings settings = plain_settings();
    settings.aa_method = rn::AaMethod::Temporal;
    settings.msaa = 4;
    rn::Camera* frame = scene.world.get<rn::Camera>(scene.camera);
    frame->viewport = {0.5f, 0, 0.5f, 1};
    frame->priority = 1;
    const rn::Camera frame_copy = *frame;
    const ecs::Entity lower = scene.world.create<jage::scene::Transform, rn::Camera>();
    *scene.world.get<jage::scene::Transform>(lower) = *scene.world.get<jage::scene::Transform>(scene.camera);
    *scene.world.get<rn::Camera>(lower) = frame_copy;
    scene.world.get<rn::Camera>(lower)->viewport = {0, 0, 0.5f, 1};
    scene.world.get<rn::Camera>(lower)->priority = 0;
    scene.world.get<rn::Camera>(lower)->main = false;
    scene.world.advance_tick();
    std::vector<float> pixels;
    for (int f = 0; f < 8; ++f) JAGE_CHECK(scene.r->render_to_float(scene.world, settings, pixels, error));
    const std::uint64_t expected_bytes = static_cast<std::uint64_t>(settings.width) * settings.height * 42;
    double difference = 0;
    for (std::uint32_t y = 0; y < settings.height; ++y)
        for (std::uint32_t x = 0; x < settings.width / 2; ++x)
            for (std::uint32_t c = 0; c < 3; ++c) {
                const std::size_t left = (static_cast<std::size_t>(y) * settings.width + x) * 4 + c;
                difference += std::fabs(static_cast<double>(pixels[left]) - static_cast<double>(pixels[left + (settings.width / 2) * 4]));
            }
    difference /= static_cast<double>(settings.width / 2 * settings.height * 3);
    std::printf("    split screen: history bytes %llu of %llu, mean half difference %.5f\n", static_cast<unsigned long long>(scene.r->stats().aa_bytes), static_cast<unsigned long long>(expected_bytes), difference);
    JAGE_CHECK(scene.r->stats().aa_bytes == expected_bytes && difference < 0.001);
}

JAGE_TEST(taa_history, a_lower_screen_camera_releases_its_history_when_covered) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    PlainScene scene;
    std::string error;
    JAGE_CHECK(scene.build(*g.dev, error));
    rn::RenderSettings settings = plain_settings();
    settings.aa_method = rn::AaMethod::Temporal;
    rn::Camera* frame = scene.world.get<rn::Camera>(scene.camera);
    frame->viewport = {0.5f, 0, 0.5f, 1};
    frame->priority = 1;
    const rn::Camera frame_copy = *frame;
    const ecs::Entity lower = scene.world.create<jage::scene::Transform, rn::Camera>();
    *scene.world.get<jage::scene::Transform>(lower) = *scene.world.get<jage::scene::Transform>(scene.camera);
    *scene.world.get<rn::Camera>(lower) = frame_copy;
    scene.world.get<rn::Camera>(lower)->viewport = {0, 0, 0.5f, 1};
    scene.world.get<rn::Camera>(lower)->priority = 0;
    scene.world.get<rn::Camera>(lower)->main = false;
    scene.world.advance_tick();
    std::vector<float> pixels;
    for (int f = 0; f < 4; ++f) JAGE_CHECK(scene.r->render_to_float(scene.world, settings, pixels, error));
    const std::uint64_t half_bytes = static_cast<std::uint64_t>(settings.width / 2) * settings.height * 42;
    JAGE_CHECK(scene.r->stats().aa_bytes == 2 * half_bytes);
    scene.world.get<rn::Camera>(lower)->viewport = {0.5f, 0, 0.5f, 1};
    scene.world.advance_tick();
    JAGE_CHECK(scene.r->render_to_float(scene.world, settings, pixels, error));
    JAGE_CHECK(scene.r->stats().aa_bytes == half_bytes);
}

namespace {
// A scaled frame without post-processing as render_frame hands it back, drawn alone into an RGBA8 target by the present form that composites it over a camera image.
struct OverFrame {
    jage::rhi::Device& dev;
    jage::rendergraph::Graph graph;
    jage::rhi::TextureHandle target;
    jage::rhi::BufferHandle readback;
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    std::uint32_t width, height, pitch;
    OverFrame(jage::rhi::Device& d, std::uint32_t w, std::uint32_t h) : dev(d), graph(d), width(w), height(h), pitch(jage::rhi::texture_copy_pitch(w * 4)) {
        jage::rhi::TextureDesc td;
        td.width = w; td.height = h;
        td.format = jage::rhi::Format::RGBA8Unorm;
        td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::CopySource;
        target = dev.create_texture(td);
        jage::rhi::BufferDesc rb;
        rb.size = static_cast<std::uint64_t>(pitch) * h;
        rb.memory = jage::rhi::MemoryKind::Readback;
        rb.usage = jage::rhi::BufferUsage::CopyDest;
        readback = dev.create_buffer(rb);
    }
    ~OverFrame() { dev.wait_idle(); graph.release(); dev.destroy(target); dev.destroy(readback); }
    bool draw(rn::Renderer& renderer, ecs::World& world, const rn::RenderSettings& s, std::vector<std::uint8_t>& out, bool& deferred, std::uint32_t& scene_width, std::string& error) {
        namespace rg = jage::rendergraph;
        namespace r = jage::rhi;
        dev.begin_frame();
        graph.begin();
        const rg::TextureId t = graph.import_texture(target, state, "target");
        const rg::TextureId id = renderer.render_frame(world, graph, s);
        if (!id.valid()) { dev.end_frame(); error = "render_frame gave no frame"; return false; }
        deferred = renderer.frame_background_deferred();
        scene_width = graph.texture_desc(id).width;
        const rn::Renderer::PostProgram* program = renderer.fullscreen_program("present.slang", "fsPresentOver", r::Format::RGBA8Unorm, 1, rn::Renderer::Blend::None, error);
        if (program == nullptr) { dev.end_frame(); return false; }
        rg::PassDesc p;
        p.name = "test-present-over";
        rg::PassAttachment a;
        a.texture = t;
        a.load = r::LoadOp::Clear;
        p.colors = {a};
        p.reads.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
        const r::PipelineHandle pipeline = rn::Renderer::pipeline_of(*program);
        const std::uint32_t sampler = renderer.sampler_index(true, false), w = width, h = height;
        const float sw = static_cast<float>(graph.texture_desc(id).width), sh = static_cast<float>(graph.texture_desc(id).height);
        r::Device* d = &dev;
        p.execute = [d, id, pipeline, sampler, w, h, sw, sh](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            ctx.list.set_pipeline(pipeline);
            std::uint32_t push[4] = {d->bindless_index(ctx.texture(id)), sampler, 0, 0};
            std::memcpy(&push[2], &sw, 4);
            std::memcpy(&push[3], &sh, 4);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(p));
        graph.export_resource(t, r::ResourceState::CopySource);
        state = r::ResourceState::CopySource;
        if (!graph.compile()) { dev.end_frame(); error = "the graph did not compile"; return false; }
        graph.execute();
        dev.end_frame();
        dev.wait_idle();
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "readback");
        cl->begin();
        cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        dev.destroy_command_list(cl);
        const auto* bytes = static_cast<const std::uint8_t*>(dev.map(readback));
        if (bytes == nullptr) { error = "the readback did not map"; return false; }
        out.resize(static_cast<std::size_t>(width) * height * 4);
        for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * width * 4, bytes + static_cast<std::size_t>(y) * pitch, static_cast<std::size_t>(width) * 4);
        dev.unmap(readback);
        return true;
    }
};
}  // namespace

// The frame's alpha stays the scene's through the resolve: a scaled frame over a camera image composites by the coverage a frame without the method has.
JAGE_TEST(taa_history, a_frame_over_a_camera_image_without_post_keeps_its_coverage) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    struct ClearBg { ~ClearBg() { rn::register_camera_background_source(nullptr); } } clear_bg;
    rn::register_camera_background_source([](ecs::World&, ecs::Entity, rn::CameraBackground& out) {
        static const std::uint8_t kGrey[16] = {128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128};
        out.width = 4; out.height = 4; out.image = 1;
        out.luminance = kGrey;
        return true;
    });
    std::vector<std::uint8_t> frames[2];
    bool deferred[2] = {false, false};
    std::uint32_t scene_width[2] = {0, 0}, method[2] = {0, 0};
    bool valid = false;
    for (int k = 0; k < 2; ++k) {
        PlainScene ps;
        JAGE_CHECK(ps.build(*g.dev, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::RenderSettings s = plain_settings();
        s.render_scale = 0.75f;
        s.render_scale_filter = rn::RenderScaleFilter::Bilinear;
        s.aa_method = k == 1 ? rn::AaMethod::Temporal : rn::AaMethod::None;
        OverFrame over(*g.dev, s.width, s.height);
        for (std::uint32_t f = 1; f <= 16; ++f) {
            const bool drawn = over.draw(*ps.r, ps.world, s, frames[k], deferred[k], scene_width[k], error);
            JAGE_CHECK(drawn);
            if (!drawn) { std::printf("    %s\n", error.c_str()); return; }
        }
        method[k] = ps.r->stats().aa_method;
        if (k == 1) valid = ps.r->stats().history_valid;
    }
    // where the scene covers a pixel and its neighbours fully, or none of them
    const std::uint32_t w = 160, h = 90;
    std::size_t covered = 0, open = 0;
    int most = 0;
    for (std::uint32_t y = 2; y + 2 < h; ++y) for (std::uint32_t x = 2; x + 2 < w; ++x) {
        int low = 255, high = 0;
        for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) {
            const int a = frames[0][((static_cast<std::size_t>(static_cast<int>(y) + dy)) * w + static_cast<std::size_t>(static_cast<int>(x) + dx)) * 4 + 3];
            low = std::min(low, a); high = std::max(high, a);
        }
        if (low != high || (low != 0 && low != 255)) continue;
        (low == 0 ? open : covered) += 1;
        const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4 + 3;
        most = std::max(most, std::abs(static_cast<int>(frames[1][i]) - static_cast<int>(frames[0][i])));
    }
    std::printf("    a frame at 0.75 over a camera image, no post-processing: the image left to the caller %d and %d, the scene %u pixels wide, method %u; %zu covered and %zu open pixels, the alpha under the method at most %d level(s) from the frame's without it\n",
                deferred[0] ? 1 : 0, deferred[1] ? 1 : 0, scene_width[1], method[1], covered, open, most);
    JAGE_CHECK(deferred[0] && deferred[1] && scene_width[0] == 120 && scene_width[1] == 120);
    JAGE_CHECK(method[1] == static_cast<std::uint32_t>(rn::AaMethod::Temporal) && valid && method[0] == 0);
    JAGE_CHECK(covered >= 1000 && open >= 500 && most <= 1);
}

namespace {
// A wall of pixel-wide greys 8 m away and a post 5 m away under a camera that turns by 2 pixels a frame; the post is gone from frame 13 on.
struct VanishScene {
    std::unique_ptr<rn::Renderer> r;
    ecs::World world;
    ecs::Entity camera, post;
    static constexpr float kStep = 1.1873f;  // degrees: 2 pixels of a 90 pixel high frame at 50 degrees
    bool build(jage::rhi::Device& dev, bool with_post, std::string& error) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        r = std::make_unique<rn::Renderer>(dev);
        if (!r->init(error)) return false;
        r->bind_mesh(0x7AD0001, r->meshes().add_primitive("taa/vanish-cube", rn::make_cube(1)));
        // the wall: every texel its own grey, about a pixel wide at 8 m; the post a flat colour inside their range, so no clip tells them apart
        jage::assets::Image img;
        img.width = img.height = 1024;
        img.pixels.resize(static_cast<std::size_t>(1024) * 1024 * 4);
        for (std::uint32_t y = 0; y < 1024; ++y) for (std::uint32_t x = 0; x < 1024; ++x) {
            std::uint32_t hash = x * 0x9E3779B1u ^ (y + 0x7F4A7C15u) * 0x85EBCA77u;
            hash ^= hash >> 15; hash *= 0x2C1B3C6Du; hash ^= hash >> 12;
            std::uint8_t* px = &img.pixels[(static_cast<std::size_t>(y) * 1024 + x) * 4];
            px[0] = px[1] = px[2] = static_cast<std::uint8_t>(40 + (hash & 63u)); px[3] = 255;
        }
        rn::GpuMaterial wall, bright;
        wall.sampler = bright.sampler = r->textures().sampler();
        wall.flags |= rn::kUnlit; bright.flags |= rn::kUnlit;
        wall.base_map = r->textures().add_mips("taa/vanish-wall", jage::assets::build_mips(img, jage::assets::TextureRole::Color, 0));
        bright.base_color[0] = bright.base_color[1] = bright.base_color[2] = 0.11f;
        r->bind_material(0x7AD0010, r->materials().add("taa/vanish-wall", wall, "Unlit", false, false));
        r->bind_material(0x7AD0011, r->materials().add("taa/vanish-post", bright, "Unlit", false, false));
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t material, jage::schema::Vec3 at, jage::schema::Vec3 scale) {
            const ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            world.get<jage::scene::Transform>(e)->scale = scale;
            world.get<rn::MeshRenderer>(e)->mesh.id = 0x7AD0001;
            world.get<rn::MeshRenderer>(e)->material.id = material;
            return e;
        };
        (void)add(0x7AD0010, {0, 0, -8}, {80, 80, 0.2f});
        if (with_post) post = add(0x7AD0011, {0, 0, -5}, {0.8f, 3.0f, 0.1f});
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        camera = world.create(camera_types);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 50; c->msaa = 4; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0.2f, 0.3f, 0.4f, 1};
        world.advance_tick();
        return true;
    }
    void step(std::uint32_t frame, bool with_post) {
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(0, kStep * (static_cast<float>(frame) - 12.5f), 0);
        if (with_post && frame == 13) world.get<jage::scene::Transform>(post)->position = {0, -500, 500};
        world.advance_tick();
    }
};
}  // namespace

// Step 3 alone: a surface that vanishes under a turning camera leaves the vector of the wall behind it, so only the depth tells the wall's pixels from its history.
JAGE_TEST(taa_history, a_surface_gone_under_a_turning_camera_is_rejected_by_its_depth) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    double trail[2][2] = {{0, 0}, {0, 0}};
    std::size_t red[2] = {0, 0}, yellow[2] = {0, 0}, footprint[2] = {0, 0};
    for (int q = 0; q < 2; ++q) {
        rn::RenderSettings s = plain_settings();
        s.aa_method = rn::AaMethod::Temporal;
        s.aa_temporal_quality = q == 0 ? rn::AaTemporalQuality::High : rn::AaTemporalQuality::Low;
        VanishScene with, without, viewed;
        JAGE_CHECK(with.build(*g.dev, true, error) && without.build(*g.dev, false, error) && viewed.build(*g.dev, true, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::vector<float> a, b, view;
        for (std::uint32_t f = 1; f <= 16; ++f) {
            with.step(f, true); without.step(f, false); viewed.step(f, true);
            rn::RenderSettings vs = s;
            if (f == 13) vs.debug_view = rn::kHistoryRejectionDebugView;
            JAGE_CHECK(with.r->render_to_float(with.world, s, a, error) && without.r->render_to_float(without.world, s, b, error) && viewed.r->render_to_float(viewed.world, vs, view, error));
            double sum = 0;
            std::size_t differ = 0;
            for (std::size_t i = 0; i < a.size(); i += 4) {
                double d = 0;
                for (std::size_t c = 0; c < 3; ++c) d += std::fabs(rn::aa_level(static_cast<double>(a[i + c])) - rn::aa_level(static_cast<double>(b[i + c])));
                sum += d / 3.0;
                if (d / 3.0 > 2.0) ++differ;
            }
            // the post's pixels of its last frame carry the sums of the frames after it
            if (f == 12) footprint[q] = differ;
            if (f == 13 || f == 16) trail[q][f == 13 ? 0 : 1] = footprint[q] != 0 ? sum / static_cast<double>(footprint[q]) : 0.0;
            if (f == 13) for (std::size_t i = 0; i < view.size(); i += 4) {
                if (view[i] > 0.5f && view[i + 1] < 0.25f) ++red[q];
                else if (view[i] > 0.25f && view[i + 1] > 0.25f) ++yellow[q];
            }
        }
    }
    std::printf("    the post covered %zu pixels; in the frame it is gone view 26 shows %zu pixels red and %zu yellow at high, %zu and %zu at low; the trail over the post's pixels one frame on and four frames on: high %.3f and %.3f levels, low %.3f and %.3f\n",
                footprint[0], red[0], yellow[0], red[1], yellow[1], trail[0][0], trail[0][1], trail[1][0], trail[1][1]);
    JAGE_CHECK(footprint[0] >= 300 && footprint[1] >= 300);
    // the vectors agree: nothing is rejected at low; the depths do not: most of the post's pixels are rejected at high
    JAGE_CHECK(red[1] == 0 && yellow[1] * 10 <= footprint[1] && yellow[0] * 10 <= footprint[0] && red[0] * 10 >= footprint[0] * 8);
    // what the depth test takes off the trail of the form without it
    JAGE_CHECK(trail[0][0] <= 0.65 * trail[1][0] && trail[0][1] <= 0.5 * trail[1][1]);
}

// The scenes' speeds are in pixels a frame: a frame the mover would leave by frame 64 is refused with the least width.
JAGE_TEST(taa_history, a_frame_too_narrow_for_a_scenes_mover_is_refused) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    for (const rn::AaSceneKind kind : {rn::AaSceneKind::Edge, rn::AaSceneKind::Character, rn::AaSceneKind::Particles}) {
        rn::AaRun run;
        run.kind = kind;
        run.width = 200;
        rn::AaMeasure m;
        std::string error;
        const bool measured = rn::measure_aa_scene(*g.dev, run, m, error);
        std::printf("    %s at 200 x 180: %s%s\n", std::string(rn::aa_scene_kind_name(kind)).c_str(), measured ? "measured" : "refused: ", error.c_str());
        JAGE_CHECK(!measured && error.find("at least") != std::string::npos);
    }
}

// High's depth test gathers: on a device without texture gathers the resolve asked at high is the resolve at low, and the renderer says so once.
JAGE_TEST(taa_history, a_device_without_gathers_resolves_at_low) {
    const jage::test::QuietDevices quiet;
    jage::rhi::DeviceDesc dd;
    dd.name = "taa-tests";
    dd.capabilities_off = {"texture_gather"};
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device(dd);
    if (!jage::test::require_graphics_device(dev, "temporal anti-aliasing")) return;
    if (rn::refusal_test::skips(*dev, "aa.method")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        JAGE_CHECK(!dev->capabilities().texture_gather && rn::temporal_capable(dev->capabilities()));
        struct Capture {
            std::vector<std::string> lines;
            static void sink(const jage::core::Diagnostic& d, void* user) {
                if (d.subsystem == "renderer" && d.message.rfind("aa.temporal_quality ", 0) == 0) static_cast<Capture*>(user)->lines.emplace_back(d.message);
            }
        } cap;
        std::string error;
        std::vector<std::uint8_t> frames[2];
        std::uint64_t bytes[2] = {0, 0};
        for (int k = 0; k < 2; ++k) {
            PlainScene ps;
            JAGE_CHECK(ps.build(*dev, error));
            rn::RenderSettings s = plain_settings();
            s.aa_method = rn::AaMethod::Temporal;
            s.aa_temporal_quality = k == 0 ? rn::AaTemporalQuality::High : rn::AaTemporalQuality::Low;
            if (k == 0) jage::core::set_diagnostic_sink(&Capture::sink, &cap);
            for (std::uint32_t f = 0; f < 8; ++f) JAGE_CHECK(ps.r->render_to_image(ps.world, s, frames[k], error));
            if (k == 0) jage::test::install_sink();
            JAGE_CHECK(ps.r->stats().aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal) && ps.r->stats().history_valid);
            bytes[k] = ps.r->stats().aa_bytes;
        }
        std::printf("    without texture gathers: %llu bytes of histories asked at high, %llu at low; the eighth frames are equal: %d; said %zu time(s)%s%s\n", static_cast<unsigned long long>(bytes[0]), static_cast<unsigned long long>(bytes[1]),
                    frames[0] == frames[1] ? 1 : 0, cap.lines.size(), cap.lines.empty() ? "" : ": ", cap.lines.empty() ? "" : cap.lines.front().c_str());
        JAGE_CHECK(bytes[0] == 160ull * 90ull * 34ull && bytes[1] == bytes[0] && !frames[0].empty() && frames[0] == frames[1] && cap.lines.size() == 1);
    }
    if (jage::jobs::started()) jage::jobs::stop();
}

namespace {
// Frame 16 of the still scene under the method from a fresh renderer, with the passes of that frame; `noise`: film grain and dithering on; `view`: that frame's debug view.
struct SharpenRun {
    std::vector<float> frame;
    std::vector<std::string> passes;
    std::uint32_t post_passes = 0;
    bool render(jage::rhi::Device& dev, float sharpness, bool post, bool noise, std::string& error, std::uint32_t view = 0) {
        rn::Renderer r(dev);
        if (!r.init(error)) return false;
        ecs::World world;
        rn::AaScene scene;
        if (!rn::build_aa_scene(r, world, rn::AaSceneKind::Still, rn::AaSceneOptions{}, 320, 180, scene, error)) return false;
        rn::RenderSettings s = rn::aa_scene_settings(320, 180);
        s.aa_method = rn::AaMethod::Temporal;
        s.aa_sharpness = sharpness;
        s.post = post;
        if (noise) {
            const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Volume>()};
            world.get<rn::Volume>(world.create(types))->profile.id = 0x7AA0040;
            rn::VolumeProfile profile;
            profile.settings.film_grain.type = {rn::FilmGrainType::Medium1, true};
            profile.settings.film_grain.intensity = {1, true};
            profile.settings.film_grain.response = {0, true};
            r.volumes().bind_profile(0x7AA0040, profile);
            world.get<rn::Camera>(scene.camera)->dithering = true;
            world.advance_tick();
        }
        for (std::uint32_t f = 1; f <= 16; ++f) {
            if (f == 16) s.debug_view = view;
            rn::draw_aa_scene(r, scene);
            if (!r.render_to_float(world, s, frame, error)) return false;
        }
        passes = r.post_pass_names();
        post_passes = r.stats().post_passes;
        return r.stats().aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal);
    }
};
// The mean over the frame of the mean absolute difference of the three channels, in levels, and the largest of a channel.
double levels_apart(const std::vector<float>& a, const std::vector<float>& b, double& most) {
    double sum = 0;
    most = 0;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) for (std::size_t c = 0; c < 3; ++c) {
        const double d = std::fabs(rn::aa_level(static_cast<double>(a[i + c])) - rn::aa_level(static_cast<double>(b[i + c])));
        sum += d / 3.0;
        most = std::max(most, d);
    }
    return a.empty() ? 0.0 : sum / static_cast<double>(a.size() / 4);
}
}  // namespace

// Sharpness 0 is the frame without the pass, with grain and dithering in the uber pass; from the smallest sharpness on the pass is the stack's last and applies them itself, unsharpened.
JAGE_TEST(taa_history, sharpness_zero_records_no_pass_and_keeps_the_bytes) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    JAGE_CHECK(rn::RenderSettings{}.aa_sharpness == 0.15f);
    SharpenRun zero, again, least, noisy_zero, sharp, noisy_sharp;
    JAGE_CHECK(zero.render(*g.dev, 0.0f, true, false, error) && again.render(*g.dev, 0.0f, true, false, error) && least.render(*g.dev, 1e-6f, true, false, error));
    JAGE_CHECK(noisy_zero.render(*g.dev, 0.0f, true, true, error) && sharp.render(*g.dev, 1.0f, true, false, error) && noisy_sharp.render(*g.dev, 1.0f, true, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const auto has = [](const SharpenRun& run) { return std::find(run.passes.begin(), run.passes.end(), "aa-sharpen") != run.passes.end(); };
    double most = 0, most_noise = 0;
    const double mean = levels_apart(zero.frame, least.frame, most);
    std::printf("    sharpness 0: %u post passes, aa-sharpen among them %d, two runs equal %d; sharpness 1e-6: %u passes, the last %s, the frame %.4f levels from it in the mean and at most %.3f\n", zero.post_passes, has(zero) ? 1 : 0,
                zero.frame == again.frame ? 1 : 0, least.post_passes, least.passes.empty() ? "" : least.passes.back().c_str(), mean, most);
    JAGE_CHECK(!has(zero) && !has(noisy_zero) && !zero.frame.empty() && zero.frame == again.frame);
    JAGE_CHECK(has(least) && !least.passes.empty() && least.passes.back() == "aa-sharpen" && least.post_passes == zero.post_passes + 1 && most <= 1.0);
    // the noise a frame carries is the same with the pass as without it: the pass adds it to the sharpened colour and sharpens none
    const double noise_zero = levels_apart(zero.frame, noisy_zero.frame, most_noise), noise_sharp = levels_apart(sharp.frame, noisy_sharp.frame, most_noise);
    std::printf("    film grain and dithering move a frame by %.3f levels in the mean at sharpness 0 and by %.3f at sharpness 1\n", noise_zero, noise_sharp);
    JAGE_CHECK(noise_zero >= 0.5 && noise_sharp >= 0.95 * noise_zero && noise_sharp <= 1.05 * noise_zero);
}

// The pass against the same filter in double on the frame at sharpness 0 and the reactive value of debug view 24, with and without post-processing: equal within the half float's step, and no channel outside its five taps.
JAGE_TEST(taa_history, the_sharpen_pass_equals_its_cpu_twin_and_stays_inside_its_taps) {
    Gpu g;
    if (!g.start()) return;
    if (rn::refusal_test::skips(*g.dev, "aa.method")) return;
    std::string error;
    const std::uint32_t w = 320, h = 180;
    for (const bool post : {true, false}) {
        SharpenRun plain, reactive_view;
        JAGE_CHECK(plain.render(*g.dev, 0.0f, post, false, error) && reactive_view.render(*g.dev, 0.0f, post, false, error, rn::kReactiveDebugView));
        if (!error.empty() || plain.frame.size() != static_cast<std::size_t>(w) * h * 4 || reactive_view.frame.size() != plain.frame.size()) { std::printf("    %s\n", error.c_str()); return; }
        const std::vector<float>& reactive = reactive_view.frame;
        const std::vector<float>& in = plain.frame;
        const auto tap = [&](long x, long y, std::size_t c) {
            const std::size_t cx = static_cast<std::size_t>(std::clamp(x, 0L, static_cast<long>(w) - 1)), cy = static_cast<std::size_t>(std::clamp(y, 0L, static_cast<long>(h) - 1));
            return static_cast<double>(in[(cy * w + cx) * 4 + c]);
        };
        for (const float sharpness : {0.3f, 1.0f}) {
            SharpenRun run;
            JAGE_CHECK(run.render(*g.dev, sharpness, post, false, error));
            if (run.frame.size() != in.size()) return;
            double apart = 0, outside = 0, moved = 0;
            std::size_t changed = 0, above_one = 0, reactive_pixels = 0;
            for (long y = 0; y < static_cast<long>(h); ++y) for (long x = 0; x < static_cast<long>(w); ++x) {
                const long at[5][2] = {{x, y}, {x, y - 1}, {x, y + 1}, {x - 1, y}, {x + 1, y}};
                double lowest_l = 1, highest_l = 0;
                for (const auto& p : at) {
                    const double l = std::sqrt(std::clamp(0.2126729 * tap(p[0], p[1], 0) + 0.7151522 * tap(p[0], p[1], 1) + 0.0721750 * tap(p[0], p[1], 2), 0.0, 1.0));
                    lowest_l = std::min(lowest_l, l); highest_l = std::max(highest_l, l);
                }
                const std::size_t i = (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4;
                const double value = std::clamp(static_cast<double>(reactive[i]), 0.0, 1.0);
                if (value > 0.0) ++reactive_pixels;
                const double lambda = 2.0 * static_cast<double>(sharpness) * (1.0 - (highest_l - lowest_l)) * (1.0 - value);
                for (std::size_t c = 0; c < 3; ++c) {
                    const double centre = tap(x, y, c);
                    double lowest = centre, highest = centre, cross = 0;
                    for (int k = 1; k < 5; ++k) { const double v = tap(at[k][0], at[k][1], c); lowest = std::min(lowest, v); highest = std::max(highest, v); cross += v; }
                    const double twin = std::clamp(centre + lambda * (centre - cross / 4.0), lowest, highest), got = static_cast<double>(run.frame[i + c]);
                    // in half float steps of the value: 1/1024 of its power of two
                    const double step = std::max(std::fabs(twin), 1e-4) / 1024.0;
                    apart = std::max(apart, std::fabs(got - twin) / step);
                    outside = std::max({outside, (lowest - got) / step, (got - highest) / step});
                    moved = std::max(moved, std::fabs(got - centre));
                    if (got != centre) ++changed;
                    if (centre > 1.0) ++above_one;
                }
                JAGE_CHECK(run.frame[i + 3] == in[i + 3]);
            }
            std::printf("    %s, sharpness %.1f: the pass is at most %.2f half float steps from its twin and %.2f outside its taps; %zu channel values moved, the most by %.4f; %zu inputs above 1, %zu pixels with a reactive value\n",
                        post ? "with post-processing" : "without post-processing", static_cast<double>(sharpness), apart, outside, changed, moved, above_one, reactive_pixels);
            JAGE_CHECK(apart <= 2.0 && outside <= 1.0 && changed >= in.size() / 16 && reactive_pixels >= 1000);
            JAGE_CHECK(std::find(run.passes.begin(), run.passes.end(), "aa-sharpen") != run.passes.end());
            // without post-processing the input is scene-linear: values above 1 are in it
            if (!post) JAGE_CHECK(above_one != 0);
        }
    }
}
