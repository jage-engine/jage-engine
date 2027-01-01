#include "jage/renderer/hlod_scene.hpp"
// Occlusion culling (manual 15, "Occlusion culling"): frames alike with it on and off over a path of turns, jumps and movers, on both stages.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/camera_depth.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"
#include "jage/renderer/quality.hpp"
#include "scenes/occlusion_bench.hpp"
#include "../src/occlusion_walk.hpp"
#include "../src/shader_internal.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;

namespace {


std::size_t pixels_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return a.size() / 4 + 1;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) if (std::memcmp(&a[i], &b[i], 4) != 0) ++n;
    return n;
}

// A wall before a field of boxes, a transparent ball and a box that slides out from behind it, the ground and the sun.
struct Scene {
    std::unique_ptr<rn::Renderer> r;
    ecs::World world;
    ecs::Entity camera, mover, wall, high, spot_light, point_light;
    std::vector<ecs::Entity> boxes;
    bool see_through = false;  // a lit slab over the field behind the wall drawn with ZTest Always and no depth write
    std::uint32_t crowd = 0;   // more small boxes of one mesh and material, by turns behind the wall and in a sheet before it
    bool locals = false;       // a soft-shadowed spot and point light, a sun without shadows and a caster above the view
    bool build(jage::rhi::Device& dev, std::uint32_t msaa, std::string& error) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        r = std::make_unique<rn::Renderer>(dev);
        if (!r->init(error)) return false;
        const std::uint32_t cube = r->meshes().add_primitive("occ/cube", rn::make_cube(1)), ball = r->meshes().add_primitive("occ/ball", rn::make_sphere(0.8f, 24, 16));
        const std::uint32_t plane = r->meshes().add_primitive("occ/ground", rn::make_plane(200, 8));
        rn::GpuMaterial grey, red, glass;
        grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
        red.base_color[0] = 0.8f; red.base_color[1] = 0.2f; red.base_color[2] = 0.1f;
        glass.base_color[0] = 0.3f; glass.base_color[1] = 0.5f; glass.base_color[2] = 0.9f; glass.base_color[3] = 0.4f;
        r->bind_mesh(0x0CC0001, cube);
        r->bind_mesh(0x0CC0002, ball);
        r->bind_mesh(0x0CC0003, plane);
        r->bind_material(0x0CC0011, r->materials().add("occ/grey", grey, "Lit", false, false));
        r->bind_material(0x0CC0012, r->materials().add("occ/red", red, "Lit", false, false));
        r->bind_material(0x0CC0013, r->materials().add("occ/glass", glass, "Lit", true, false));
        rn::GpuMaterial seen = red;
        rn::RenderState always;
        always.ztest = 1 + 8;
        always.depth_write = false;
        seen.render_state = rn::make_render_state(always);
        r->bind_material(0x0CC0014, r->materials().add("occ/seen", seen, "Lit", false, false));
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t mesh, std::uint64_t material, jage::schema::Vec3 at, jage::schema::Vec3 scale) {
            const ecs::Entity e = world.create(types);
            jage::scene::Transform* tr = world.get<jage::scene::Transform>(e);
            tr->position = at;
            tr->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = material;
            return e;
        };
        (void)add(0x0CC0003, 0x0CC0011, {0, 0, 0}, {1, 1, 1});
        wall = add(0x0CC0001, 0x0CC0011, {0, 4, 0}, {20, 8, 0.5f});
        for (int z = 0; z < 8; ++z)
            for (int x = 0; x < 8; ++x) boxes.push_back(add(0x0CC0001, 0x0CC0012, {-7.0f + 2.0f * static_cast<float>(x), 0.5f + 0.25f * static_cast<float>(x % 3), -4.0f - 2.0f * static_cast<float>(z)}, {1, 1, 1}));
        // beside the wall, seen past its ends
        for (int k = 0; k < 6; ++k) (void)add(0x0CC0001, 0x0CC0012, {(k % 2 == 0 ? -1.0f : 1.0f) * (12.0f + static_cast<float>(k)), 0.5f, -6.0f - static_cast<float>(k)}, {1, 1, 1});
        for (std::uint32_t k = 0; k < crowd; ++k) {
            const float column = static_cast<float>(k / 2 % 50), row = static_cast<float>(k / 100);
            const jage::schema::Vec3 behind{0.32f * column - 7.84f, 0.2f, -4.0f - 0.6f * row}, before{0.31f * column - 7.6f, 0.2f + 0.35f * row, 1.5f};
            (void)add(0x0CC0001, 0x0CC0012, k % 2 == 0 ? behind : before, {0.3f, 0.3f, 0.3f});
        }
        (void)add(0x0CC0002, 0x0CC0013, {2, 1.5f, -3}, {1, 1, 1});
        mover = add(0x0CC0001, 0x0CC0012, {0, 1, -2}, {1.5f, 1.5f, 1.5f});
        if (see_through) (void)add(0x0CC0001, 0x0CC0014, {0, 0.05f, -11}, {16, 0.1f, 16});
        const ecs::TypeId light_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        const ecs::Entity sun = world.create(light_types);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40, 30, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; l->intensity = 2; l->shadows = !locals;
        if (locals) {
            // the spot over the ground before the wall, the caster above the camera's view under it, the point light among the field
            high = add(0x0CC0001, 0x0CC0011, {0, 6, 6}, {1, 1, 1});
            const ecs::Entity spot = spot_light = world.create(light_types);
            world.get<jage::scene::Transform>(spot)->position = {0, 9, 6};
            world.get<jage::scene::Transform>(spot)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Light* sl = world.get<rn::Light>(spot);
            sl->kind = rn::LightKind::Spot; sl->intensity = 3000; sl->range = 15; sl->spot_angle = 70; sl->shadows = true; sl->soft_shadows = true; sl->source_radius = 0.2f;
            const ecs::Entity point = point_light = world.create(light_types);
            world.get<jage::scene::Transform>(point)->position = {0, 3, -10};
            rn::Light* pl = world.get<rn::Light>(point);
            pl->kind = rn::LightKind::Point; pl->intensity = 3000; pl->range = 15; pl->shadows = true; pl->soft_shadows = true; pl->source_radius = 0.2f;
        }
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        camera = world.create(camera_types);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 60; c->msaa = msaa; c->near_plane = 0.1f; c->far_plane = 400; c->clear_flags = rn::CameraClearFlags::SolidColor;
        c->ev100 = 1;  // the 2-lux sun and the lamps show; at the default 15 every frame is black
        world.advance_tick();
        return true;
    }
    // the boxes' indices lie in a geometry pool page as 16-bit indices past their vertices, where the runs' first index counts from
    [[nodiscard]] bool pooled_16_bit_indices() const {
        const rn::GpuLod& l = r->meshes().mesh(r->meshes().find("occ/cube"))->lods[0];
        return l.page != 0xFFFFFFFFu && l.index_offset > 0 && l.index_type == jage::rhi::IndexType::UInt16;
    }
    // frame f of the path: still, a step, a fast turn and back, a jump behind the wall and back, then the mover sliding out
    void pose(std::uint32_t f) {
        struct Pose { float x, z, yaw; };
        static constexpr Pose kPath[] = {{0, 10, 0}, {0.2f, 9.8f, 2}, {0.2f, 9.8f, 70}, {0.2f, 9.8f, 0}, {0, -30, 180}, {0, 10, 0}, {0, 10, 0}, {0, 10, 0}, {0, 10, 0}, {0, 10, 0}, {0, 10, 0}};
        const Pose& p = kPath[f];
        jage::scene::Transform* tr = world.get<jage::scene::Transform>(camera);
        tr->position = {p.x, 1.7f, p.z};
        tr->rotation = rn::quat_from_euler_degrees(-4, p.yaw, 0);
        world.get<jage::scene::Transform>(mover)->position = {static_cast<float>(f) * 1.5f, 1, -2};
        world.advance_tick();
    }
};
constexpr std::uint32_t kPathFrames = 11;
constexpr std::uint32_t kOcclusionAutoPauseFrames = rn::kOcclusionAutoPause + 8;

rn::RenderSettings settings_for(rn::Occlusion occlusion, rn::CullStage stage) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180;
    s.occlusion = occlusion;
    s.cull_stage = stage;
    return s;
}
}  // namespace

namespace {
// Copies the frame's three depth buffers after the opaques: the depth-normals prepass's, the occlusion prepass's and the forward pass's.
class DepthBuffers final : public rn::RendererFeature {
public:
    explicit DepthBuffers(jage::rhi::Device& device) : device_(device) {}
    ~DepthBuffers() override { for (const jage::rhi::BufferHandle b : buffers_) if (b.valid()) device_.destroy(b); }
    [[nodiscard]] std::string_view name() const noexcept override { return "depth buffers"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    [[nodiscard]] bool requires_depth_normals() const noexcept override { return true; }
    [[nodiscard]] bool requires_prepass_depth() const noexcept override { return true; }
    [[nodiscard]] bool requires_occlusion_depth() const noexcept override { return true; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        const jage::rendergraph::TextureId ids[3] = {frame.prepass_zbuffer, frame.occlusion_zbuffer, frame.depth};
        width_ = frame.width; height_ = frame.height;
        pitch_ = jage::rhi::texture_copy_pitch(width_ * 4);
        for (std::size_t k = 0; k < 3; ++k) {
            copied[k] = ids[k].valid();
            if (!copied[k]) continue;
            if (!buffers_[k].valid()) {
                jage::rhi::BufferDesc bd;
                bd.size = static_cast<std::uint64_t>(pitch_) * height_;
                bd.memory = jage::rhi::MemoryKind::Readback;
                bd.usage = jage::rhi::BufferUsage::CopyDest;
                buffers_[k] = device_.create_buffer(bd);
            }
            jage::rendergraph::PassDesc p;
            p.name = "depth-readback";
            p.reads = {jage::rendergraph::ResourceUse{ids[k], jage::rendergraph::Access::CopySource}};
            p.side_effects = true;
            p.execute = [id = ids[k], buffer = buffers_[k], pitch = pitch_](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buffer, 0, pitch); };
            (void)frame.graph.add_pass(std::move(p));
        }
    }
    // The last frame's buffer k as the depths' bits, row by row; empty when the frame had none.
    [[nodiscard]] std::vector<std::uint32_t> bits(std::size_t k) {
        std::vector<std::uint32_t> out;
        device_.wait_idle();
        const auto* bytes = copied[k] ? static_cast<const std::uint8_t*>(device_.map(buffers_[k])) : nullptr;
        if (bytes == nullptr) return out;
        out.resize(static_cast<std::size_t>(width_) * height_);
        for (std::uint32_t y = 0; y < height_; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * width_, bytes + static_cast<std::size_t>(y) * pitch_, width_ * 4u);
        device_.unmap(buffers_[k]);
        return out;
    }
    bool copied[3] = {false, false, false};

private:
    jage::rhi::Device& device_;
    jage::rhi::BufferHandle buffers_[3];
    std::uint32_t width_ = 0, height_ = 0, pitch_ = 0;
};
}  // namespace

JAGE_TEST(occlusiongpu, camera_depth_keeps_the_same_clipping_planes_and_compare_meanings) {
    using C = jage::rhi::CompareOp;
    for (const bool rev : {false, true}) {
        const rn::CameraDepth depth{rev};
        JAGE_CHECK(depth.nearer() == (rev ? C::Greater : C::Less));
        JAGE_CHECK(depth.nearer_equal() == (rev ? C::GreaterEqual : C::LessEqual));
        JAGE_CHECK(depth.compare(C::Greater) == (rev ? C::Less : C::Greater));
        JAGE_CHECK(depth.compare(C::GreaterEqual) == (rev ? C::LessEqual : C::GreaterEqual));
        for (const auto op : {C::Equal, C::NotEqual, C::Always, C::Never}) JAGE_CHECK(depth.compare(op) == op);
        JAGE_CHECK(depth.bias(1.0f) == (rev ? -1.0f : 1.0f));
        JAGE_CHECK(depth.bias(-2.0f) == (rev ? 2.0f : -2.0f));
        JAGE_CHECK(depth.bias(-0.5f) == (rev ? 0.5f : -0.5f));
        JAGE_CHECK(depth.farthest() == (rev ? jage::rhi::DepthResolve::Minimum : jage::rhi::DepthResolve::Farthest));
        for (const bool ortho : {false, true}) {
            constexpr float n = 0.02f, f = 1000;
            const auto base = ortho ? rn::Mat4::orthographic(3, 2, n, f) : rn::Mat4::perspective(0.7f, 1.5f, n, f);
            const auto p = depth.projection(base, n, f, ortho);
            JAGE_CHECK(std::fabs(depth.at_distance(p, static_cast<double>(n)) - (1 - depth.clear())) < 1e-6f);
            JAGE_CHECK(std::fabs(depth.at_distance(p, static_cast<double>(f)) - depth.clear()) < 1e-6f);
            if (!rev) JAGE_CHECK(std::memcmp(base.m, p.m, sizeof base.m) == 0);
            if (rev && !ortho) JAGE_CHECK(depth.at_distance(p, 39.996) > depth.at_distance(p, 40.0));
            const auto reflected = depth.oblique(base);
            const auto a = base.transform({1, 2, -3, 1}), b = reflected.transform({1, 2, -3, 1});
            JAGE_CHECK(a.x == b.x && a.y == b.y && a.w == b.w && std::fabs(b.z - (rev ? a.w - a.z : a.z)) < 1e-6f);
        }
    }
}

// One mesh at one transform has one depth to the bit in the depth-normals prepass, the occlusion prepass and the forward pass of every Lit variant.
JAGE_TEST(occlusiongpu, the_prepasses_and_the_forward_pass_of_every_variant_write_byte_equal_depth) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    auto owned = std::make_unique<DepthBuffers>(*dev);
    DepthBuffers& depths = *owned;
    r.add_feature(std::move(owned));
    r.bind_mesh(0x0CD0001, r.meshes().add_primitive("occ/invariant-ball", rn::make_sphere(1.0f, 48, 32)));
    struct Variant { const char* name; std::uint32_t flags; bool occluder; };
    static constexpr Variant kVariants[] = {{"opaque", 0, true}, {"unlit", rn::kUnlit, true}, {"simple", rn::kSimpleLit, true}, {"coat", rn::kClearCoat, true},
                                            {"detail", rn::kDetail, true}, {"clip", rn::kAlphaClip, false}, {"fade", rn::kUserValueFade, false}};
    ecs::World world;
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    std::vector<ecs::Entity> balls;
    for (int k = 0; k < 24; ++k) {
        const ecs::Entity e = world.create(types);
        const float x = static_cast<float>(k % 6), y = static_cast<float>(k / 6);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {431.37f - 8.1f + 3.17f * x, 12.21f - 4.4f + 2.93f * y, -773.3f - 1.37f * static_cast<float>(k % 5)};
        t->rotation = rn::quat_from_euler_degrees(13.0f * x, 37.0f + 11.0f * y, 5.0f * static_cast<float>(k));
        t->scale = {1.3f, 1.1f, 0.9f};
        world.get<rn::MeshRenderer>(e)->mesh.id = 0x0CD0001;
        balls.push_back(e);
    }
    const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
    const ecs::Entity camera = world.create(camera_types);
    rn::Camera* c = world.get<rn::Camera>(camera);
    c->fov = 60; c->msaa = 1; c->near_plane = 0.02f; c->far_plane = 400; c->clear_flags = rn::CameraClearFlags::SolidColor;
    world.get<jage::scene::Transform>(camera)->position = {431.1f, 12.4f, -760.7f};
    world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-3, 7, 2);
    const auto clear = std::bit_cast<std::uint32_t>(rn::camera_depth(*dev).clear());
    std::vector<std::uint32_t> first;
    const auto apart = [](const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
        if (a.size() != b.size() || a.empty()) return a.size() + 1;
        std::size_t n = 0;
        for (std::size_t i = 0; i < a.size(); ++i) n += a[i] != b[i] ? 1u : 0u;
        return n;
    };
    for (std::size_t v = 0; v < std::size(kVariants); ++v) {
        rn::GpuMaterial m;
        m.flags = kVariants[v].flags;
        m.alpha_cutoff = 0;
        const std::uint64_t id = 0x0CD0010 + v;
        r.bind_material(id, r.materials().add(std::string("occ/invariant-") + kVariants[v].name, m, "Lit", false, false));
        for (const ecs::Entity e : balls) world.get<rn::MeshRenderer>(e)->material.id = id;
        world.advance_tick();
        std::vector<std::uint8_t> img;
        rn::RenderSettings s = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
        s.width = 640; s.height = 360; s.msaa = 1;
        r.reset_history();
        JAGE_CHECK(r.render_to_image(world, s, img, error));
        JAGE_CHECK(depths.copied[0] && depths.copied[2]);
        const std::vector<std::uint32_t> prepass = depths.bits(0), forward = depths.bits(2);
        if (v == 0) first = forward;
        const auto covered = static_cast<std::size_t>(std::count_if(forward.begin(), forward.end(), [clear](std::uint32_t b) { return b != clear; }));
        const std::size_t by_prepass = apart(prepass, forward), by_variant = apart(first, forward);
        std::printf("    %s: %zu pixels covered; apart from the forward depth: %zu in the depth-normals prepass, %zu in the first variant", kVariants[v].name, covered, by_prepass, by_variant);
        JAGE_CHECK(covered > 20000 && by_prepass == 0 && by_variant == 0);
        if (kVariants[v].occluder) {
            JAGE_CHECK(r.stats().occlusion && r.stats().occlusion_prepass_draws > 0 && depths.copied[1]);
            const std::size_t by_occlusion = apart(depths.bits(1), forward);
            std::printf(", %zu in the occlusion prepass", by_occlusion);
            JAGE_CHECK(by_occlusion == 0);
        }
        std::printf("\n");
    }
}

JAGE_TEST(occlusiongpu, frames_are_byte_equal_with_occlusion_on_and_off_over_turns_jumps_and_movers_on_both_stages) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev->capabilities())) stages.push_back(rn::CullStage::Gpu);
    std::string error;
    std::vector<std::vector<rn::Renderer::OcclusionList>> lists_of[2];
    for (const std::uint32_t msaa : {4u, 1u})
        for (std::size_t si = 0; si < stages.size(); ++si) {
            Scene on, off;
            JAGE_CHECK(on.build(*dev, msaa, error));
            JAGE_CHECK(off.build(*dev, msaa, error));
            if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
            std::uint64_t culled = 0, tested = 0, cuts = 0, phase_two = 0;
            for (std::uint32_t f = 0; f < kPathFrames; ++f) {
                on.pose(f);
                off.pose(f);
                std::vector<std::uint8_t> a, b;
                JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Occlusion::On, stages[si]), a, error));
                JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Occlusion::Off, stages[si]), b, error));
                const rn::RenderStats& st = on.r->stats();
                JAGE_CHECK(st.occlusion && !off.r->stats().occlusion);
                JAGE_CHECK(st.gpu_cull == (stages[si] == rn::CullStage::Gpu));
                JAGE_CHECK(st.occlusion_culled <= st.occlusion_tested);
                culled += st.occlusion_culled; tested += st.occlusion_tested; cuts += st.occlusion_cut ? 1 : 0; phase_two += st.occlusion_phase_two;
                const std::size_t apart = pixels_apart(a, b);
                if (apart != 0) std::printf("    msaa %u stage %zu frame %u: %zu pixels apart\n", msaa, si, f, apart);
                JAGE_CHECK(apart == 0);
                if (msaa == 4) {
                    std::vector<rn::Renderer::OcclusionList> lists;
                    JAGE_CHECK(on.r->occlusion_lists(lists, error));
                    lists_of[si].push_back(std::move(lists));
                }
            }
            std::printf("    msaa %u, %s stage: %llu of %llu tested entries culled over %u frames, %llu cuts, %llu drawn in phase two\n", msaa, si == 0 ? "cpu" : "gpu", static_cast<unsigned long long>(culled),
                        static_cast<unsigned long long>(tested), kPathFrames, static_cast<unsigned long long>(cuts), static_cast<unsigned long long>(phase_two));
            // the wall hides the field: the mechanism culls, the first frame, the turns and the jumps are cuts, the mover is drawn in phase two
            JAGE_CHECK(culled >= 64 * 6);
            JAGE_CHECK(cuts >= 4);
            JAGE_CHECK(phase_two > 0);
            JAGE_CHECK(on.r->late_pipelines() == 0);
        }
    // both stages list the same entries in the same order, per material, mesh and level (the GPU stage keeps a draw per key that lists none)
    if (stages.size() == 2) {
        using Lists = std::map<std::array<std::uint32_t, 3>, std::pair<std::vector<std::uint32_t>, std::vector<std::uint32_t>>>;
        const auto by_key = [](const std::vector<rn::Renderer::OcclusionList>& lists) {
            Lists out;
            for (const rn::Renderer::OcclusionList& l : lists) {
                auto& [a, b] = out[{l.material, l.mesh, l.lod}];
                a.insert(a.end(), l.phase_a.begin(), l.phase_a.end());
                b.insert(b.end(), l.phase_b.begin(), l.phase_b.end());
            }
            std::erase_if(out, [](const auto& kv) { return kv.second.first.empty() && kv.second.second.empty(); });
            return out;
        };
        JAGE_CHECK(lists_of[0].size() == lists_of[1].size());
        std::size_t entries = 0;
        for (std::size_t f = 0; f < lists_of[0].size() && f < lists_of[1].size(); ++f) {
            const Lists c = by_key(lists_of[0][f]), g = by_key(lists_of[1][f]);
            JAGE_CHECK(c == g);
            for (const auto& [key, ab] : c) entries += ab.first.size() + ab.second.size();
        }
        JAGE_CHECK(entries > 0);
    }
}

// A single sample of unlit albedo carries one object's three-bit id. Black belongs to the clear.
JAGE_TEST(occlusiongpu, a_walk_keeps_every_visible_id_through_turns_three_cuts_and_an_opening_door) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling") || rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    using Transform = jage::scene::Transform;
    std::string error;
    rn::Renderer on(*dev), off(*dev);
    if (!on.init(error) || !off.init(error)) { JAGE_CHECK(false); return; }
    ecs::World world;
    for (auto* r : {&on, &off}) r->bind_mesh(1, r->meshes().add_primitive("walk/box", rn::make_cube(1)));
    const ecs::TypeId types[] = {ecs::type_id<Transform>(), ecs::type_id<rn::MeshRenderer>()};
    const auto box = [&](std::uint32_t id, jage::schema::Vec3 at, jage::schema::Vec3 size) {
        rn::GpuMaterial m;
        for (std::uint32_t k = 0; k < 3; ++k) m.base_color[k] = (id & (1u << k)) ? 1.0f : 0.0f;
        const auto e = world.create(types);
        world.get<Transform>(e)->position = at;
        world.get<Transform>(e)->scale = size;
        auto& mr = *world.get<rn::MeshRenderer>(e);
        mr.mesh.id = 1;
        mr.material.id = 10 + id;
        for (auto* r : {&on, &off}) r->bind_material(mr.material.id, r->materials().add("walk/" + std::to_string(id), m, "Lit", false, false));
        return e;
    };
    // no ground closes the view under the wall, so it reaches far enough down for a coarse depth texel behind the boxes
    const auto door = box(1, {0, 2, 0}, {4, 12, 0.25f});
    box(2, {-6, 2, 0}, {8, 12, 0.25f});
    box(3, {6, 2, 0}, {8, 12, 0.25f});
    box(4, {0, 1, -3}, {1, 2, 1});
    box(5, {-5, 1, -4}, {1, 2, 1});
    box(6, {5, 1, -4}, {1, 2, 1});
    box(7, {3, 1, 4}, {1, 2, 1});
    const ecs::TypeId camera[] = {ecs::type_id<Transform>(), ecs::type_id<rn::Camera>()};
    const auto eye = world.create(camera);
    auto& c = *world.get<rn::Camera>(eye);
    c.clear_flags = rn::CameraClearFlags::SolidColor;
    c.clear_color = {0, 0, 0, 1};
    c.msaa = 1;
    c.ev100 = 0;
    auto s = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
    s.width = 96; s.height = 54; s.msaa = 1;
    s.shadows = false; s.post = false;
    s.aa_method = rn::AaMethod::None;
    s.debug_view = rn::kUnlitDebugView;
    const auto ids = [](const std::vector<std::uint8_t>& image) {
        std::uint32_t seen = 0;
        for (std::size_t p = 0; p < image.size(); p += 4) {
            const unsigned id = (image[p] > 128 ? 1u : 0u) | (image[p + 1] > 128 ? 2u : 0u) | (image[p + 2] > 128 ? 4u : 0u);
            if (id) seen |= 1u << id;
        }
        return seen;
    };
    std::uint32_t all = 0, hidden = 0;
    std::vector<std::uint8_t> a, b;
    for (std::uint32_t f = 0; f < 600; ++f) {
        const auto step = f % 150;
        const bool behind = (f / 150) % 2 != 0;
        const bool cut = f != 0 && step == 0;
        if (cut) { on.cut_camera(); off.cut_camera(); }
        auto& t = *world.get<Transform>(eye);
        t.position = {(static_cast<float>(step) - 50) * 0.02f, 1.5f, behind ? -11.0f : 10.0f};
        t.rotation = rn::quat_from_euler_degrees(0, (behind ? 180.0f : 0.0f) + (step >= 90 && step < 105 ? 55.0f : 0.0f), 0);
        world.get<Transform>(door)->position.y = step >= 50 && step < 120 ? 14.0f : 2.0f;
        world.advance_tick();
        s.occlusion = rn::Occlusion::On;
        if (!on.render_to_image(world, s, a, error)) { JAGE_CHECK(false); return; }
        s.occlusion = rn::Occlusion::Off;
        if (!off.render_to_image(world, s, b, error)) { JAGE_CHECK(false); return; }
        const auto shown = ids(a), reference = ids(b);
        if (shown != reference || a != b) {
            std::printf("    frame %u: seen %u, reference %u, %zu pixels apart\n", f, shown, reference, pixels_apart(a, b));
            JAGE_CHECK(false);
            return;
        }
        JAGE_CHECK(on.stats().occlusion && !off.stats().occlusion);
        if (cut || step == 90 || step == 105) JAGE_CHECK(on.stats().occlusion_cut);
        if (!behind && (step == 49 || step == 50)) JAGE_CHECK(((shown & (1u << 4)) != 0) == (step == 50));
        hidden += on.stats().occlusion_culled;
        all |= shown;
    }
    JAGE_CHECK(all == 0xfeu && hidden > 0);
}

JAGE_TEST(occlusiongpu, the_street_hides_more_than_the_rooftops_on_the_desktop_tiers) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling") || rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    for (const bool above : {false, true}) {
        rn::Renderer r(*dev);
        if (!r.init(error)) { JAGE_CHECK(false); return; }
        ecs::World world;
        rn::street::build(r, world, above, rn::street::props);
        rn::QualityRequest q;
        q.tier = above ? "medium" : "high";
        q.capabilities = &dev->capabilities();
        auto s = rn::resolve_quality(q).settings;
        JAGE_CHECK(s.occlusion == rn::Occlusion::Auto);
        s.width = 640; s.height = 360;
        s.shadows = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.aa_method = rn::AaMethod::None;
        s.msaa = 4;
        std::vector<std::uint8_t> trial, a, b;
        JAGE_CHECK(r.render_to_image(world, s, trial, error));
        const auto st = r.stats();
        JAGE_CHECK(st.instances == rn::street::walls + rn::street::houses * rn::street::props);
        JAGE_CHECK(st.occlusion && st.occlusion_tested == st.visible && st.occlusion_tested_triangles == st.triangles);
        JAGE_CHECK(st.occlusion_culled > 0 && st.occlusion_culled < st.visible);
        JAGE_CHECK((st.occlusion_culled_triangles >= rn::kOcclusionAutoTriangles) == !above);
        JAGE_CHECK(r.render_to_image(world, s, a, error));
        JAGE_CHECK(r.stats().occlusion_paused == above && r.stats().occlusion == !above);
        s.occlusion = rn::Occlusion::Off;
        JAGE_CHECK(r.render_to_image(world, s, b, error));
        JAGE_CHECK(trial == b);
        JAGE_CHECK(a == b);
    }
}

// A device that resolves no depth to its farthest sample draws the bound of each fragment instead: the same frames.
JAGE_TEST(occlusiongpu, frames_are_byte_equal_with_occlusion_on_and_off_without_the_farthest_depth_resolve) {
    const jage::test::QuietDevices quiet;
    jage::rhi::DeviceDesc dd;
    dd.name = "occlusion-tests";
    dd.capabilities_off = {"depth_resolve_farthest", "depth_resolve_min"};
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device(dd);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    JAGE_CHECK(!rn::camera_depth(*dev).can_resolve(dev->capabilities()));
    std::string error;
    Scene on, off;
    JAGE_CHECK(on.build(*dev, 4, error) && off.build(*dev, 4, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::uint64_t culled = 0;
    for (std::uint32_t f = 0; f < kPathFrames; ++f) {
        on.pose(f);
        off.pose(f);
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), a, error));
        JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Occlusion::Off, rn::CullStage::Cpu), b, error));
        culled += on.r->stats().occlusion_culled;
        JAGE_CHECK(pixels_apart(a, b) == 0);
    }
    JAGE_CHECK(culled >= 64 * 6);
}

// Under the temporal method's jitter the occluders' pyramid is drawn jittered and the test rectangles take the same raster projection,
// so occlusion still changes no pixel over the path's turns, jumps and the mover.
JAGE_TEST(occlusiongpu, frames_are_byte_equal_with_occlusion_on_and_off_under_jitter) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev->capabilities())) stages.push_back(rn::CullStage::Gpu);
    std::string error;
    for (std::size_t si = 0; si < stages.size(); ++si) {
        Scene on, off;
        JAGE_CHECK(on.build(*dev, 1, error));
        JAGE_CHECK(off.build(*dev, 1, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::uint64_t culled = 0;
        std::size_t apart_frames = 0;
        for (std::uint32_t f = 0; f < kPathFrames; ++f) {
            on.pose(f);
            off.pose(f);
            rn::RenderSettings s_on = settings_for(rn::Occlusion::On, stages[si]), s_off = settings_for(rn::Occlusion::Off, stages[si]);
            s_on.aa_method = s_off.aa_method = rn::AaMethod::Temporal;
            std::vector<std::uint8_t> a, b;
            JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
            JAGE_CHECK(on.r->stats().occlusion && on.r->frame_jitter().phase == f % 8);
            culled += on.r->stats().occlusion_culled;
            const std::size_t apart = pixels_apart(a, b);
            if (apart != 0) { std::printf("    stage %zu frame %u: %zu pixels apart\n", si, f, apart); ++apart_frames; }
        }
        std::printf("    %s stage under jitter: %llu entries culled over %u frames, %zu frames apart\n", si == 0 ? "cpu" : "gpu", static_cast<unsigned long long>(culled), kPathFrames, apart_frames);
        JAGE_CHECK(apart_frames == 0);
        JAGE_CHECK(culled >= 64 * 6);
    }
}

// The test rectangles take the raster projection: under a reference offset of 2 and of 40 pixels the occluders' pyramid moves with the
// image, and occlusion still changes no pixel; rectangles without the offset cull what shows past the wall's ends.
JAGE_TEST(occlusiongpu, frames_under_a_reference_offset_are_byte_equal_with_occlusion_on_and_off) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    Scene on, off;
    JAGE_CHECK(on.build(*dev, 1, error));
    JAGE_CHECK(off.build(*dev, 1, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::size_t apart_frames = 0;
    std::uint64_t culled = 0;
    for (std::uint32_t f = 5; f < kPathFrames; ++f) {
        on.pose(f);
        off.pose(f);
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), a, error));
        JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Occlusion::Off, rn::CullStage::Cpu), b, error));
        for (const float shift : {2.0f, 40.0f}) {
            rn::RenderSettings s_on = settings_for(rn::Occlusion::On, rn::CullStage::Cpu), s_off = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
            s_on.reference_offset = s_off.reference_offset = true;
            s_on.reference_offset_pixels[0] = s_off.reference_offset_pixels[0] = shift;
            JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
            JAGE_CHECK(on.r->stats().occlusion);
            culled += on.r->stats().occlusion_culled;
            const std::size_t apart = pixels_apart(a, b);
            if (apart != 0) { std::printf("    frame %u, offset %.0f: %zu pixels apart\n", f, static_cast<double>(shift), apart); ++apart_frames; }
        }
    }
    std::printf("    under reference offsets: %llu entries culled, %zu frames apart\n", static_cast<unsigned long long>(culled), apart_frames);
    JAGE_CHECK(apart_frames == 0);
    JAGE_CHECK(culled > 0);
}

// A box 0.6 pixels past a wall's edge under a reference offset of 2 pixels: the test rectangle of the raster projection keeps the column
// it shows in; a rectangle without the offset lies 2 pixels left, inside the wall's pyramid, and culls it.
JAGE_TEST(occlusiongpu, a_box_just_past_an_occluders_edge_draws_under_a_reference_offset) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    rn::RenderSettings base = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
    const float aspect = static_cast<float>(base.width) / static_cast<float>(base.height);
    const float p00 = 1.0f / (std::tan(30.0f * 3.14159265f / 180.0f) * aspect);
    // the world x at depth d of a pixel column's ndc (camera at the origin looking down -z)
    const auto x_at = [&](float column, float d) { return (2.0f * column / static_cast<float>(base.width) - 1.0f) * d / p00; };
    std::vector<std::uint8_t> images[2];
    for (int k = 0; k < 2; ++k) {
        Scene sc;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        sc.r = std::make_unique<rn::Renderer>(*dev);
        JAGE_CHECK(sc.r->init(error));
        const std::uint32_t cube = sc.r->meshes().add_primitive("occ/cube", rn::make_cube(1));
        rn::GpuMaterial grey, red;
        grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
        red.base_color[0] = 1; red.base_color[1] = 0.1f; red.base_color[2] = 0.1f;
        sc.r->bind_mesh(0x0CC0001, cube);
        sc.r->bind_material(0x0CC0011, sc.r->materials().add("occ/grey", grey, "Unlit", false, false));
        sc.r->bind_material(0x0CC0012, sc.r->materials().add("occ/red", red, "Unlit", false, false));
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto add = [&](std::uint64_t material, jage::schema::Vec3 at, jage::schema::Vec3 scale) {
            const ecs::Entity e = sc.world.create(types);
            jage::scene::Transform* tr = sc.world.get<jage::scene::Transform>(e);
            tr->position = at;
            tr->scale = scale;
            rn::MeshRenderer* mr = sc.world.get<rn::MeshRenderer>(e);
            mr->mesh.id = 0x0CC0001;
            mr->material.id = material;
        };
        // the wall's front face at 5 m, its right edge at column 162.2; the box's front face at 10 m, its right edge at column 162.8, 0.12 m wide
        const float wall_edge = x_at(162.2f, 5.0f), box_edge = x_at(162.8f, 10.0f);
        add(0x0CC0011, {wall_edge - 10.0f, 0, -5.25f}, {20, 10, 0.5f});
        add(0x0CC0012, {box_edge - 0.06f, 0, -10.06f}, {0.12f, 0.12f, 0.12f});
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        sc.camera = sc.world.create(camera_types);
        rn::Camera* c = sc.world.get<rn::Camera>(sc.camera);
        c->fov = 60; c->msaa = 1; c->near_plane = 0.1f; c->far_plane = 400; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        sc.world.advance_tick();
        rn::RenderSettings s = settings_for(k == 0 ? rn::Occlusion::On : rn::Occlusion::Off, rn::CullStage::Cpu);
        for (int f = 0; f < 3; ++f) JAGE_CHECK(sc.r->render_to_image(sc.world, s, images[k], error));
        s.reference_offset = true;
        s.reference_offset_pixels[0] = 2.0f;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(sc.r->render_to_image(sc.world, s, images[k], error));
        if (k == 0) JAGE_CHECK(sc.r->stats().occlusion && sc.r->stats().occlusion_tested > 0);
    }
    // the box's pixels in the shifted frame: red ones in the row through its middle
    std::size_t red_on = 0, red_off = 0;
    const std::uint32_t row = base.height / 2;
    for (std::uint32_t x = 0; x < base.width; ++x) {
        const std::size_t i = (static_cast<std::size_t>(row) * base.width + x) * 4;
        if (images[0][i] > 150 && images[0][i] > images[0][i + 1] + 60) ++red_on;
        if (images[1][i] > 150 && images[1][i] > images[1][i + 1] + 60) ++red_off;
    }
    const std::size_t apart = pixels_apart(images[0], images[1]);
    std::printf("    the box's pixels in the middle row: %zu with occlusion on, %zu off; %zu pixels apart\n", red_on, red_off, apart);
    JAGE_CHECK(red_off > 0 && apart == 0);
}

JAGE_TEST(occlusiongpu, off_records_no_pass_and_on_records_the_four_after_the_shadows_and_the_debug_views_draw_theirs_without_a_late_pipeline) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    Scene sc;
    JAGE_CHECK(sc.build(*dev, 4, error));
    sc.pose(0);
    std::vector<std::string> order;
    const auto passes = [&](const rn::RenderSettings& s) {
        jage::rhi::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        td.name = "occlusion-test-target";
        const jage::rhi::TextureHandle target = dev->create_texture(td);
        jage::rendergraph::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "occlusion-test-target");
        sc.r->render(sc.world, graph, id, s);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        std::vector<std::string> names;
        if (graph.compile()) {
            graph.execute();
            order.clear();
            for (const jage::rendergraph::PassStats& p : graph.frame_data().passes) {
                order.push_back(p.name);
                if (p.name.starts_with("occlusion") || p.name.starts_with("depth-pyramid")) names.push_back(p.name);
            }
        }
        dev->end_frame();
        dev->wait_idle();
        graph.release();
        dev->destroy(target);
        return names;
    };
    // the ambient occlusion builds a pyramid of its own: occlusion's is the one more with it on
    const auto pyramids = [](const std::vector<std::string>& names) { return std::count(names.begin(), names.end(), std::string("depth-pyramid-0")); };
    const std::vector<std::string> off = passes(settings_for(rn::Occlusion::Off, rn::CullStage::Cpu));
    JAGE_CHECK(std::none_of(off.begin(), off.end(), [](const std::string& n) { return n.starts_with("occlusion"); }));
    JAGE_CHECK(!sc.r->stats().occlusion && sc.r->stats().occlusion_prepass_draws == 0);
    // the order needs a shadows pass in this frame: the sun's cached levels drew theirs in the first
    rn::RenderSettings on_settings = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
    on_settings.sun_shadow_cache = false;
    on_settings.occlusion_shadows = on_settings.occlusion_depth_normals = rn::Occlusion::Off;
    const std::vector<std::string> on = passes(on_settings);
    for (const char* name : {"occlusion-select", "occlusion-prepass", "occlusion-test"}) JAGE_CHECK(std::find(on.begin(), on.end(), name) != on.end());
    JAGE_CHECK(pyramids(on) == pyramids(off) + 1);
    JAGE_CHECK(sc.r->stats().occlusion_prepass_draws > 0 && sc.r->stats().occlusion_pyramid_levels > 0);
    // the chain writes the store buffer the shadow pass reads: recorded before it, the shadow pass would wait for it
    const auto at = [&](std::string_view name) { return static_cast<std::size_t>(std::find(order.begin(), order.end(), name) - order.begin()); };
    JAGE_CHECK(at("shadows") < order.size() && at("forward") < order.size());
    JAGE_CHECK(at("shadows") < at("occlusion-select") && at("occlusion-test") < at("forward"));
    // the shadow views' test reads the camera's pyramid: the chain and its own passes come before the views that draw its lists
    on_settings.occlusion_shadows = rn::Occlusion::On;
    const std::vector<std::string> shadowed = passes(on_settings);
    for (const char* name : {"occlusion-froxels", "occlusion-receivers", "occlusion-shadow-test"}) JAGE_CHECK(std::find(shadowed.begin(), shadowed.end(), name) != shadowed.end());
    JAGE_CHECK(pyramids(shadowed) == pyramids(off) + 2);
    JAGE_CHECK(sc.r->stats().occlusion_shadows && sc.r->stats().occlusion_shadow_views > 0);
    JAGE_CHECK(at("occlusion-shadow-test") < at("shadows") && at("occlusion-test") < at("occlusion-froxels"));
    rn::RenderSettings view = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
    view.debug_view = 18;
    std::vector<std::string> names = passes(view);
    JAGE_CHECK(std::find(names.begin(), names.end(), "occlusion-pyramid-view") != names.end());
    view.debug_view = 19;
    names = passes(view);
    JAGE_CHECK(std::find(names.begin(), names.end(), "occlusion-culled-view") != names.end());
    // the views change the image; the lit one is the same with them asked of a camera that culls nothing
    std::vector<std::uint8_t> lit, pyramid, culled;
    sc.pose(1);
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), lit, error));
    view.debug_view = 18;
    JAGE_CHECK(sc.r->render_to_image(sc.world, view, pyramid, error));
    view.debug_view = 19;
    JAGE_CHECK(sc.r->render_to_image(sc.world, view, culled, error));
    JAGE_CHECK(pixels_apart(lit, pyramid) > lit.size() / 8 && pixels_apart(lit, culled) > 0);
    JAGE_CHECK(sc.r->late_pipelines() == 0);
}

// Casters whose shadows fall only behind the wall leave the shadow views drawn every frame, and every frame of the path, the one behind the
// wall that sees the field among them, is the same as without occlusion; with the caches on no view is tested.
JAGE_TEST(occlusiongpu, shadow_casters_behind_what_the_camera_sees_leave_the_shadow_views_and_the_frame_stays) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev->capabilities())) stages.push_back(rn::CullStage::Gpu);
    std::string error;
    for (const std::uint32_t msaa : {1u, 4u})
        for (const rn::CullStage stage : stages) {
            Scene on, off;
            JAGE_CHECK(on.build(*dev, msaa, error));
            JAGE_CHECK(off.build(*dev, msaa, error));
            if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
            JAGE_CHECK(on.pooled_16_bit_indices());
            rn::RenderSettings s_on = settings_for(rn::Occlusion::On, stage), s_off = settings_for(rn::Occlusion::Off, stage);
            s_on.occlusion_shadows = rn::Occlusion::On;
            s_on.sun_shadow_cache = s_off.sun_shadow_cache = false;
            s_on.local_shadow_cache = s_off.local_shadow_cache = false;
            std::uint64_t tested = 0, culled = 0, culled_triangles = 0;
            std::uint32_t froxels = 0;
            for (std::uint32_t f = 0; f < kPathFrames; ++f) {
                on.pose(f);
                off.pose(f);
                std::vector<std::uint8_t> a, b;
                JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
                JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
                const rn::RenderStats& st = on.r->stats();
                JAGE_CHECK(st.occlusion_shadows && st.occlusion_shadow_views > 0 && st.occlusion_shadow_buckets > 0);
                JAGE_CHECK(st.occlusion_shadow_casters_culled <= st.occlusion_shadow_casters_tested);
                tested += st.occlusion_shadow_casters_tested;
                culled += st.occlusion_shadow_casters_culled;
                culled_triangles += st.occlusion_shadow_culled_triangles;
                froxels = std::max(froxels, st.occlusion_shadow_froxels);
                const std::size_t apart = pixels_apart(a, b);
                if (apart != 0) std::printf("    msaa %u stage %d frame %u: %zu pixels apart\n", msaa, static_cast<int>(stage), f, apart);
                JAGE_CHECK(apart == 0);
            }
            std::printf("    msaa %u, %s stage: %llu of %llu tested casters culled (%llu triangles) over %u frames, at most %u froxels reached\n", msaa, stage == rn::CullStage::Gpu ? "gpu" : "cpu",
                        static_cast<unsigned long long>(culled), static_cast<unsigned long long>(tested), static_cast<unsigned long long>(culled_triangles), kPathFrames, froxels);
            JAGE_CHECK(culled > 0 && culled < tested);
            JAGE_CHECK(froxels > 0 && froxels < rn::kOcclusionFroxelsX * rn::kOcclusionFroxelsY * rn::kOcclusionFroxelsZ);
            JAGE_CHECK(on.r->late_pipelines() == 0);
            // kept tiles hold every caster: with the sun's cache on no view is tested
            rn::RenderSettings cached = s_on;
            cached.sun_shadow_cache = true;
            std::vector<std::uint8_t> a;
            JAGE_CHECK(on.r->render_to_image(on.world, cached, a, error));
            JAGE_CHECK(on.r->stats().occlusion && !on.r->stats().occlusion_shadows);
        }
    // a soft-shadowed spot and point light with the penumbra's search: their views cull, and the caster above the view keeps its shadow
    for (const std::uint32_t msaa : {1u, 4u})
        for (const rn::CullStage stage : stages) {
            Scene on, off;
            on.locals = off.locals = true;
            JAGE_CHECK(on.build(*dev, msaa, error) && off.build(*dev, msaa, error));
            rn::RenderSettings s_on = settings_for(rn::Occlusion::On, stage), s_off = settings_for(rn::Occlusion::Off, stage);
            s_on.occlusion_shadows = rn::Occlusion::On;
            s_on.sun_shadow_cache = s_off.sun_shadow_cache = false;
            s_on.local_shadow_cache = s_off.local_shadow_cache = false;
            s_on.shadow_penumbra = s_off.shadow_penumbra = rn::ShadowPenumbraTier::High;
            std::uint64_t culled = 0;
            std::vector<std::uint8_t> first;
            for (std::uint32_t f = 0; f < kPathFrames; ++f) {
                on.pose(f);
                off.pose(f);
                std::vector<std::uint8_t> a, b;
                JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
                JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
                JAGE_CHECK(on.r->stats().occlusion_shadows && on.r->stats().occlusion_shadow_views > 0);
                culled += on.r->stats().occlusion_shadow_casters_culled;
                const std::size_t apart = pixels_apart(a, b);
                if (apart != 0) std::printf("    local lights, msaa %u stage %d frame %u: %zu pixels apart\n", msaa, static_cast<int>(stage), f, apart);
                JAGE_CHECK(apart == 0);
                if (f == 0) first = a;
            }
            std::printf("    local lights, msaa %u, %s stage: %llu casters culled over %u frames\n", msaa, stage == rn::CullStage::Gpu ? "gpu" : "cpu", static_cast<unsigned long long>(culled), kPathFrames);
            JAGE_CHECK(culled > 0);
            // the caster above the view shows only by its shadow, which the frame drew
            off.pose(0);
            std::vector<std::uint8_t> with, without, unlit_with, unlit_without;
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, with, error));
            JAGE_CHECK(pixels_apart(with, first) == 0);
            rn::RenderSettings no_shadows = s_off;
            no_shadows.shadows = false;
            JAGE_CHECK(off.r->render_to_image(off.world, no_shadows, unlit_with, error));
            off.world.get<jage::scene::Transform>(off.high)->position = {500, 6, 6};
            off.world.advance_tick();
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, without, error));
            JAGE_CHECK(off.r->render_to_image(off.world, no_shadows, unlit_without, error));
            const std::size_t shadow_pixels = pixels_apart(with, without);
            JAGE_CHECK(shadow_pixels > 0 && pixels_apart(unlit_with, unlit_without) == 0);
            if (msaa == 1 && stage == rn::CullStage::Cpu) std::printf("    the caster above the view darkens %zu pixels\n", shadow_pixels);
            // the local cache keeps its tiles: no local view is tested
            rn::RenderSettings cached = s_on;
            cached.local_shadow_cache = true;
            std::vector<std::uint8_t> a;
            JAGE_CHECK(on.r->render_to_image(on.world, cached, a, error));
            JAGE_CHECK(on.r->stats().occlusion && !on.r->stats().occlusion_shadows);
        }
    // a lit box behind the wall drawn with ZTest Always shows past the occluders: no view is tested and the frame stays
    {
        Scene on, off;
        on.see_through = off.see_through = true;
        JAGE_CHECK(on.build(*dev, 1, error) && off.build(*dev, 1, error));
        rn::RenderSettings s_on = settings_for(rn::Occlusion::On, rn::CullStage::Cpu), s_off = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
        s_on.occlusion_shadows = rn::Occlusion::On;
        s_on.sun_shadow_cache = s_off.sun_shadow_cache = false;
        for (std::uint32_t f = 0; f < 2; ++f) {
            on.pose(f);
            off.pose(f);
            std::vector<std::uint8_t> a, b;
            JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
            JAGE_CHECK(on.r->stats().occlusion && !on.r->stats().occlusion_shadows);
            JAGE_CHECK(pixels_apart(a, b) == 0);
        }
    }
    // auto: a frame that culls fewer shadow triangles than kOcclusionAutoTriangles pauses the test for kOcclusionAutoPause frames
    {
        Scene sc;
        JAGE_CHECK(sc.build(*dev, 1, error));
        rn::RenderSettings s = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
        s.occlusion_shadows = rn::Occlusion::Auto;
        s.sun_shadow_cache = false;
        sc.pose(0);
        std::vector<char> tested;
        for (std::uint32_t f = 0; f < kOcclusionAutoPauseFrames; ++f) {
            std::vector<std::uint8_t> a;
            JAGE_CHECK(sc.r->render_to_image(sc.world, s, a, error));
            JAGE_CHECK(sc.r->stats().occlusion_shadows != sc.r->stats().occlusion_shadows_paused);
            tested.push_back(sc.r->stats().occlusion_shadows ? 1 : 0);
        }
        std::size_t lead = 0, pause = 0;
        while (lead < tested.size() && tested[lead] != 0) ++lead;
        while (lead + pause < tested.size() && tested[lead + pause] == 0) ++pause;
        std::printf("    auto: %zu frames tested, then %zu paused, then tested again\n", lead, pause);
        JAGE_CHECK(lead >= 1 && lead <= dev->frames_in_flight() + 1);
        JAGE_CHECK(pause >= rn::kOcclusionAutoPause && pause <= rn::kOcclusionAutoPause + 1 && lead + pause < tested.size());
    }
}

// The depth-normals prepass draws phase B's lists at one sample and lists of its own test at one sample under four: the frame with the
// ambient occlusion it feeds is the same as without occlusion, and the prepass leaves the field behind the wall out.
JAGE_TEST(occlusiongpu, depth_normals_prepass_draws_only_what_the_test_left_at_one_and_four_samples) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    for (const std::uint32_t msaa : {1u, 4u}) {
        Scene on, off;
        JAGE_CHECK(on.build(*dev, msaa, error));
        JAGE_CHECK(off.build(*dev, msaa, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        JAGE_CHECK(on.pooled_16_bit_indices());
        rn::RenderSettings s_on = settings_for(rn::Occlusion::On, rn::CullStage::Cpu), s_off = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
        s_on.depth_normals_prepass = s_off.depth_normals_prepass = true;
        s_on.ambient_occlusion = s_off.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        s_on.occlusion_depth_normals = rn::Occlusion::On;
        std::uint64_t culled = 0;
        for (std::uint32_t f = 0; f < kPathFrames; ++f) {
            on.pose(f);
            off.pose(f);
            std::vector<std::uint8_t> a, b;
            JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
            JAGE_CHECK(off.r->render_to_image(off.world, s_off, b, error));
            const rn::RenderStats& st = on.r->stats();
            JAGE_CHECK(st.depth_normals && st.occlusion_depth_normals);
            JAGE_CHECK(st.occlusion_depth_normals_own == (msaa > 1));
            culled += st.occlusion_depth_normals_culled;
            const std::size_t apart = pixels_apart(a, b);
            if (apart != 0) std::printf("    msaa %u frame %u: %zu pixels apart\n", msaa, f, apart);
            JAGE_CHECK(apart == 0);
        }
        std::printf("    msaa %u: %llu entries left out of the depth-normals prepass over %u frames\n", msaa, static_cast<unsigned long long>(culled), kPathFrames);
        JAGE_CHECK(culled >= 64 * 6);
        JAGE_CHECK(on.r->late_pipelines() == 0);
        // off: the prepass draws its own lists
        s_on.occlusion_depth_normals = rn::Occlusion::Off;
        std::vector<std::uint8_t> a;
        JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error));
        JAGE_CHECK(on.r->stats().occlusion && !on.r->stats().occlusion_depth_normals && on.r->stats().occlusion_depth_normals_culled == 0);
    }
}

JAGE_TEST(occlusiongpu, an_orthographic_camera_an_odd_size_and_a_box_across_the_near_plane_draw_as_without_occlusion) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    for (const bool ortho : {false, true}) {
        Scene on, off;
        JAGE_CHECK(on.build(*dev, 4, error) && off.build(*dev, 4, error));
        std::uint64_t culled = 0;
        for (Scene* sc : {&on, &off}) {
            rn::Camera* c = sc->world.get<rn::Camera>(sc->camera);
            c->orthographic = ortho;
            c->ortho_size = 6;
            // a box through the near plane left of and below the image centre, before the wall
            const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
            const ecs::Entity e = sc->world.create(types);
            jage::scene::Transform* tr = sc->world.get<jage::scene::Transform>(e);
            tr->position = {-0.03f, 1.68f, 9.9f};
            tr->scale = {0.1f, 0.1f, 0.1f};
            rn::MeshRenderer* mr = sc->world.get<rn::MeshRenderer>(e);
            mr->mesh.id = 0x0CC0001;
            mr->material.id = 0x0CC0012;
        }
        for (std::uint32_t f = 0; f < kPathFrames; ++f) {
            on.pose(f);
            off.pose(f);
            rn::RenderSettings a = settings_for(rn::Occlusion::On, rn::CullStage::Cpu), b = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
            a.width = b.width = 321;
            a.height = b.height = 181;
            std::vector<std::uint8_t> ia, ib;
            JAGE_CHECK(on.r->render_to_image(on.world, a, ia, error) && off.r->render_to_image(off.world, b, ib, error));
            JAGE_CHECK(on.r->stats().occlusion);
            culled += on.r->stats().occlusion_culled;
            const std::size_t apart = pixels_apart(ia, ib);
            if (apart != 0) std::printf("    %s frame %u: %zu pixels apart\n", ortho ? "orthographic" : "perspective", f, apart);
            JAGE_CHECK(apart == 0);
        }
        std::printf("    %s at 321 x 181: %llu entries culled over %u frames\n", ortho ? "orthographic" : "perspective", static_cast<unsigned long long>(culled), kPathFrames);
        JAGE_CHECK(culled >= 64 * 4);
    }
}

// A solid wall can still lose its fragments: what then shows behind it is there with occlusion on as well.
JAGE_TEST(occlusiongpu, a_wall_that_loses_its_fragments_hides_nothing_they_would_have_covered) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    enum class Way : std::uint8_t { Whole, StencilWrites, Stencil, Never, Greater, Equal, NoDepth, FrontCulled, SheetFromBehind, Mirrored, Fading };
    enum class Sees : std::uint8_t { TheSame, Behind };  // against the whole wall's picture
    struct Case { Way way; const char* name; Sees sees; };
    static constexpr Case kCases[] = {{Way::Whole, "whole", Sees::TheSame}, {Way::StencilWrites, "stencil written", Sees::TheSame}, {Way::Stencil, "stencil test", Sees::Behind},
                                      {Way::Never, "depth test Never", Sees::Behind}, {Way::Greater, "depth test Greater", Sees::Behind}, {Way::Equal, "depth test Equal", Sees::Behind},
                                      {Way::NoDepth, "no depth write", Sees::TheSame}, {Way::FrontCulled, "front faces culled", Sees::TheSame},
                                      {Way::SheetFromBehind, "one-sided sheet from behind", Sees::Behind}, {Way::Mirrored, "mirrored", Sees::TheSame}, {Way::Fading, "fading between levels", Sees::Behind}};
    for (const std::uint32_t msaa : {4u, 1u}) {
        Scene on, off;
        JAGE_CHECK(on.build(*dev, msaa, error) && off.build(*dev, msaa, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        for (Scene* sc : {&on, &off}) {
            sc->r->configure_stencil(true);
            sc->r->bind_mesh(0x0CC0008, sc->r->meshes().add_primitive("occ/sheet", rn::make_plane(1, 1)));
        }
        std::vector<std::uint8_t> whole;
        std::uint32_t whole_hides = 0;
        for (const Case& c : kCases) {
            for (Scene* sc : {&on, &off}) {
                rn::GpuMaterial m;
                rn::RenderState state;
                if (c.way == Way::Never || c.way == Way::Greater || c.way == Way::Equal) state.ztest = c.way == Way::Never ? 2u : c.way == Way::Greater ? 6u : 4u;
                if (c.way == Way::NoDepth) state.depth_write = false;
                if (c.way == Way::FrontCulled) state.cull = 1;
                if (c.way != Way::Whole) m.render_state = rn::make_render_state(state);
                const std::uint32_t handle = sc->r->materials().add(std::string("occ/way-") + c.name, m, "Lit", false, false);
                if (c.way == Way::Stencil) sc->r->materials().set_stencil(handle, rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Equal, 8, 255, 0}), 8);
                if (c.way == Way::StencilWrites) sc->r->materials().set_stencil(handle, rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Always, 8, 255, 255, rn::StencilOp::Replace}), 8);
                const std::uint64_t id = 0x0CC0040 + static_cast<std::uint64_t>(c.way);
                sc->r->bind_material(id, handle);
                rn::MeshRenderer* mr = sc->world.get<rn::MeshRenderer>(sc->wall);
                mr->material.id = id;
                mr->mesh.id = c.way == Way::SheetFromBehind ? 0x0CC0008 : 0x0CC0001;
                jage::scene::Transform* t = sc->world.get<jage::scene::Transform>(sc->wall);
                // the sheet lies in its own x-z plane and faces up: turned, its back is to the camera
                t->rotation = rn::quat_from_euler_degrees(c.way == Way::SheetFromBehind ? -90.0f : 0.0f, 0, 0);
                t->scale = c.way == Way::SheetFromBehind ? jage::schema::Vec3{20, 1, 8} : jage::schema::Vec3{c.way == Way::Mirrored ? -20.0f : 20.0f, 8, 0.5f};
                if (c.way == Way::Fading) {
                    const ecs::Entity group = sc->world.create<jage::scene::Transform, rn::LodGroup>();
                    sc->world.get<jage::scene::Transform>(group)->position = {0, 4, 0};
                    rn::LodGroup* g = sc->world.get<rn::LodGroup>(group);
                    g->size = 1; g->cross_fade = true;
                    g->levels.push_back({0.9f, 1}); g->levels.push_back({0.01f, 1}); g->levels.push_back({0.001f, 0});
                    JAGE_CHECK(sc->world.add(sc->wall, ecs::type_id<rn::LodMember>()));
                    *sc->world.get<rn::LodMember>(sc->wall) = rn::LodMember{jage::schema::EntityRef{group.id()}, 1};
                }
                sc->pose(0);
            }
            std::vector<std::uint8_t> a, b;
            rn::RenderSettings s = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
            s.stencil = true;
            JAGE_CHECK(on.r->render_to_image(on.world, s, a, error));
            s.occlusion = rn::Occlusion::Off;
            JAGE_CHECK(off.r->render_to_image(off.world, s, b, error));
            const std::uint32_t hides = on.r->stats().occlusion_culled;
            if (c.way == Way::Whole) { whole = b; whole_hides = hides; }
            const std::size_t apart = pixels_apart(a, b), shown = pixels_apart(whole, b);
            std::printf("    msaa %u, %s: %u entries culled, %zu pixels apart, %zu unlike the whole wall\n", msaa, c.name, hides, apart, shown);
            JAGE_CHECK(apart == 0 && on.r->stats().occlusion && on.r->stencil_active());
            if (c.sees == Sees::Behind) JAGE_CHECK(shown > 1000);
            if (c.way == Way::Whole || c.way == Way::StencilWrites) JAGE_CHECK(hides >= 64 && hides == whole_hides);
            if (c.way == Way::Fading) JAGE_CHECK(off.r->stats().lod_fading > 0);
        }
        JAGE_CHECK(on.r->late_pipelines() == 0);
    }
}

// The programs that draw a wall's depth are shared and stand before its own forward one does, or without it for good.
JAGE_TEST(occlusiongpu, a_wall_whose_program_is_in_the_making_or_refused_hides_nothing) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev->capabilities())) stages.push_back(rn::CullStage::Gpu);
    std::string error;
    for (const std::uint32_t msaa : {4u, 1u})
        for (const rn::CullStage stage : stages) {
            Scene on, off;
            JAGE_CHECK(on.build(*dev, msaa, error) && off.build(*dev, msaa, error));
            if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
            rn::GpuMaterial grey;
            grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
            // two Lit walls that write the stencil their own way: a forward program each, the depth program of the plain one
            for (Scene* sc : {&on, &off}) {
                sc->r->configure_stencil(true);
                for (const std::uint8_t mask : {std::uint8_t{255}, std::uint8_t{15}}) {
                    const std::uint32_t handle = sc->r->materials().add("occ/writes-" + std::to_string(mask), grey, "Lit", false, false);
                    sc->r->materials().set_stencil(handle, rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Always, 8, 255, mask, rn::StencilOp::Replace}), 8);
                    sc->r->bind_material(0x0CC0050 + mask, handle);
                }
                sc->pose(0);
            }
            std::vector<std::uint8_t> a, b;
            const auto hidden = [&](const char* name, std::uint64_t material) {
                std::size_t apart = 0;
                for (Scene* sc : {&on, &off}) { sc->world.get<rn::MeshRenderer>(sc->wall)->material.id = material; sc->world.advance_tick(); }
                for (int k = 0; k < 3; ++k) {
                    rn::RenderSettings s = settings_for(rn::Occlusion::On, stage);
                    s.stencil = true;
                    JAGE_CHECK(on.r->render_to_image(on.world, s, a, error));
                    s.occlusion = rn::Occlusion::Off;
                    JAGE_CHECK(off.r->render_to_image(off.world, s, b, error));
                    apart = std::max(apart, pixels_apart(a, b));
                }
                std::printf("    msaa %u, %s stage, %s: %u entries culled, %zu pixels apart\n", msaa, stage == rn::CullStage::Gpu ? "gpu" : "cpu", name, on.r->stats().occlusion_culled, apart);
                JAGE_CHECK(apart == 0 && on.r->stats().occlusion);
                return on.r->stats().occlusion_culled;
            };
            JAGE_CHECK(hidden("plain wall", 0x0CC0011) >= 64);
            const std::vector<std::uint8_t> whole = b;
            for (Scene* sc : {&on, &off}) sc->r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
            (void)hidden("in the making", 0x0CC0050 + 255);
            JAGE_CHECK(pixels_apart(whole, b) > 1000);  // what stands behind it shows
            for (int round = 0; round < 3; ++round) {
                for (Scene* sc : {&on, &off}) while (sc->r->step_threaded_pipelines()) {}
                (void)hidden("on its way", 0x0CC0050 + 255);
            }
            JAGE_CHECK(hidden("made", 0x0CC0050 + 255) >= 64 && pixels_apart(whole, b) < 1000);
            for (Scene* sc : {&on, &off}) { sc->r->set_threaded_pipelines(false); sc->r->refuse_pipelines(" stencil "); }
            (void)hidden("refused", 0x0CC0050 + 15);
            JAGE_CHECK(pixels_apart(whole, b) > 1000);
        }
}

JAGE_TEST(occlusiongpu, a_camera_or_a_renderer_switched_off_is_drawn_as_without_occlusion) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    Scene sc;
    JAGE_CHECK(sc.build(*dev, 4, error));
    sc.pose(0);
    std::vector<std::uint8_t> image;
    sc.r->cut_camera();
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), image, error));
    JAGE_CHECK(sc.r->stats().occlusion && sc.r->stats().occlusion_cut && sc.r->stats().occlusion_culled > 0);
    const std::uint32_t all_culled = sc.r->stats().occlusion_culled;
    // the wall no occluder: nothing hides the field
    sc.world.get<rn::MeshRenderer>(sc.wall)->occluder = false;
    sc.world.advance_tick();
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), image, error));
    JAGE_CHECK(sc.r->stats().occlusion && sc.r->stats().occlusion_culled == 0);
    sc.world.get<rn::MeshRenderer>(sc.wall)->occluder = true;
    // every box behind the wall an occludee no more
    for (const ecs::Entity e : sc.boxes) sc.world.get<rn::MeshRenderer>(e)->occludee = false;
    sc.world.advance_tick();
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), image, error));
    JAGE_CHECK(sc.r->stats().occlusion && sc.r->stats().occlusion_tested > 0);
    const std::uint32_t without_boxes = sc.r->stats().occlusion_culled;
    JAGE_CHECK(without_boxes + 64 <= all_culled);
    // the camera's switch
    sc.world.get<rn::Camera>(sc.camera)->occlusion_culling = false;
    sc.world.advance_tick();
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::On, rn::CullStage::Cpu), image, error));
    JAGE_CHECK(!sc.r->stats().occlusion);
    // Auto: a scene below kOcclusionAutoRecords draws without it
    sc.world.get<rn::Camera>(sc.camera)->occlusion_culling = true;
    sc.world.advance_tick();
    JAGE_CHECK(sc.r->render_to_image(sc.world, settings_for(rn::Occlusion::Auto, rn::CullStage::Cpu), image, error));
    JAGE_CHECK(!sc.r->stats().occlusion);
}

// Bug: while a change from four samples to one waited, the prepass found no stages of the form still drawn, bound no camera and hid nothing.
JAGE_TEST(occlusiongpu, a_wall_hides_the_same_while_a_change_of_the_samples_waits) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    Scene sc;
    if (!sc.build(*dev, 4, error)) { JAGE_CHECK(false); return; }
    rn::RenderSettings settings = settings_for(rn::Occlusion::On, rn::CullStage::Cpu);
    settings.msaa = 4;
    std::vector<std::uint8_t> image;
    const auto hidden = [&] {
        JAGE_CHECK(sc.r->render_to_image(sc.world, settings, image, error) && error.empty());
        return sc.r->stats().occlusion_culled;
    };
    sc.pose(0);
    std::uint32_t before = 0, waited = 0, changed = 0;
    for (int k = 0; k < 12; ++k) before = hidden();  // the counts of a frame arrive frames later
    sc.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    sc.r->set_settings_wait(std::int64_t{600} * 1'000'000'000);
    settings.msaa = 1;
    for (int k = 0; k < 12; ++k) {
        changed += hidden() != before ? 1 : 0;
        waited += sc.r->stats().held_settings ? 1 : 0;
    }
    std::printf("    %u entries hidden before, another number in %u of %u frames that waited\n", before, changed, waited);
    JAGE_CHECK(before > 40 && waited == 12 && changed == 0);
    sc.r->set_threaded_pipelines(false);
}

namespace {
void view_cube(Scene& sc, std::uint64_t material, float x, float z) {
    const auto e = sc.world.create<jage::scene::Transform, rn::MeshRenderer>();
    sc.world.get<jage::scene::Transform>(e)->position = {x, 0, z};
    auto& mr = *sc.world.get<rn::MeshRenderer>(e);
    mr.mesh.id = 0x0CC0001;
    mr.material.id = material;
    mr.layers = 8;
}

// Submit like the player, without the immediate settlement of a render to an image.
jage::core::json::Value view_frame(jage::rhi::Device& dev, Scene& sc, const rn::RenderSettings& s, std::vector<std::string>& names) {
    namespace r = jage::rhi;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    const auto target = dev.create_texture(td);
    jage::rendergraph::Graph graph(dev);
    dev.begin_frame();
    graph.begin();
    const auto id = graph.import_texture(target, r::ResourceState::Common, "work-target");
    sc.r->render(sc.world, graph, id, s);
    graph.export_resource(id, r::ResourceState::Common);
    const bool ready = graph.compile();
    JAGE_CHECK(ready);
    names.clear();
    if (ready) {
        graph.execute();
        for (const auto& p : graph.frame_data().passes) names.emplace_back(p.name);
    }
    dev.end_frame();
    dev.wait_idle();
    const auto row = ready && s.view_work ? sc.r->take_view_work(1) : jage::core::json::Value{};
    graph.release();
    dev.destroy(target);
    return row;
}
}  // namespace

JAGE_TEST(occlusiongpu, capturing_a_frame_leaves_the_auto_pause_on_the_same_submission) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling") || rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    std::vector<std::string> names;
    std::vector<bool> pauses[2];
    for (unsigned capture = 0; capture < 2; ++capture) {
        Scene sc;
        if (!sc.build(*dev, 1, error)) { JAGE_CHECK(false); return; }
        sc.world.get<rn::Camera>(sc.camera)->layers = 8;
        view_cube(sc, 0x0CC0012, 0, -5);
        for (std::uint32_t i = 0; i < rn::kOcclusionAutoRecords; ++i) view_cube(sc, 0x0CC0012, 0, -1000);
        sc.world.advance_tick();
        auto s = settings_for(rn::Occlusion::Auto, rn::CullStage::Cpu);
        s.shadows = false;
        s.view_work = capture != 0;
        for (std::uint32_t frame = 0; frame < dev->frames_in_flight() + 4u; ++frame) {
            const auto row = view_frame(*dev, sc, s, names);
            const auto& stats = sc.r->stats();
            pauses[capture].push_back(stats.occlusion_paused);
            JAGE_CHECK(stats.occlusion != stats.occlusion_paused);
            if (s.view_work && stats.occlusion) {
                JAGE_CHECK(!row.find("error"));
                const auto* counts = row.find("occlusion");
                JAGE_CHECK(counts && counts->find("occlusion_tested") && counts->find("occlusion_culled") &&
                           counts->find("occlusion_tested")->as_int() == 1 && counts->find("occlusion_culled")->as_int() == 0);
            }
        }
    }
    JAGE_CHECK(pauses[0] == pauses[1] && !pauses[0].front() && pauses[0].back());
}

JAGE_TEST(occlusiongpu, the_forward_rows_follow_the_graph_through_a_late_opaque) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "forward passes") || !dev->capabilities().independent_blend) return;
    Scene sc;
    std::string error;
    if (!sc.build(*dev, 1, error)) { JAGE_CHECK(false); return; }
    sc.world.get<rn::Camera>(sc.camera)->layers = 8;
    view_cube(sc, 0x0CC0012, -1, -5);
    view_cube(sc, 0x0CC0013, 1, -5);
    auto s = settings_for(rn::Occlusion::Off, rn::CullStage::Cpu);
    s.shadows = s.post = false;
    s.msaa = 1;
    s.view_work = true;
    std::vector<std::string> names;
    for (bool split : {false, true}) {
        if (split) {
            rn::GpuMaterial late;
            late.sampler = sc.r->textures().sampler();
            const auto material = sc.r->materials().add("occ/late", late, "Lit", false, false);
            sc.r->materials().set_queue(material, 2990);
            sc.r->bind_material(0x0CC0015, material);
            view_cube(sc, 0x0CC0015, 0, -5);
        }
        sc.world.advance_tick();
        const auto row = view_frame(*dev, sc, s, names);
        JAGE_CHECK(sc.r->stats().forward_split == split && row.find("passes"));
        if (!row.find("passes")) return;
        std::map<std::string, std::uint64_t> draws;
        for (const auto& part : row.find("passes")->as_array()) {
            const auto& pass = part.find("pass")->as_string();
            if (!pass.starts_with("forward")) continue;
            JAGE_CHECK(std::find(names.begin(), names.end(), pass) != names.end());
            draws[std::string(pass)] += part.find("instances")->as_uint();
        }
        if (split) JAGE_CHECK(draws["forward-opaque"] == 1 && draws["forward-opaque-late"] == 1 && draws["forward-transparent"] == 1);
        else JAGE_CHECK(draws["forward"] == 2);
    }
}

JAGE_TEST(occlusiongpu, auto_prepares_the_kernels_before_the_store_crosses_the_threshold) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    Scene sc;
    if (!sc.build(*dev, 1, error)) { JAGE_CHECK(false); return; }
    const auto settings = settings_for(rn::Occlusion::Auto, rn::CullStage::Cpu);
    const auto kernels = [&] {
        std::vector<std::uint8_t> image;
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        JAGE_CHECK(sc.r->render_to_image(sc.world, settings, image, error));
        const auto made = jage::rhi::take_noted_objects();
        jage::rhi::note_objects(false);
        return std::count_if(made.begin(), made.end(), [](const auto& o) {
            return o.kind == "compute pipeline" && (o.name == "csSelect" || o.name == "csTest" || o.name == "csSums" || o.name == "csPlace" || o.name == "csRuns" || o.name == "csFroxels");
        });
    };
    JAGE_CHECK(kernels() == 6);
    JAGE_CHECK(!sc.r->stats().occlusion);
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    const auto add = [&] {
        const auto e = sc.world.create(types);
        sc.world.get<jage::scene::Transform>(e)->position = {0, 0, -1000};
        auto& mr = *sc.world.get<rn::MeshRenderer>(e);
        mr.mesh.id = 0x0CC0001;
        mr.material.id = 0x0CC0012;
    };
    for (std::uint32_t i = sc.r->stats().instances; i + 1 < rn::kOcclusionAutoRecords; ++i) add();
    sc.world.advance_tick();
    JAGE_CHECK(kernels() == 0);
    JAGE_CHECK(sc.r->stats().instances == rn::kOcclusionAutoRecords - 1 && !sc.r->stats().occlusion && !sc.r->stats().occlusion_prepass_draws);
    add();
    sc.world.advance_tick();
    JAGE_CHECK(kernels() == 0);
    JAGE_CHECK(sc.r->stats().instances == rn::kOcclusionAutoRecords && sc.r->stats().occlusion);
}

namespace {
// Lists over 1024 records, walked by the kernels and by one loop on the CPU: what stays keeps its order, what the test leaves out too.
struct Walked {
    using Words = std::vector<std::uint32_t>;
    static constexpr std::uint32_t kRecords = 1024, kFill = 0xABABABABu, kFirstRecord = 1;  // a record is 15 steps of 16 bytes
    jage::rhi::Device& dev;
    std::array<rn::Renderer::Shader, rn::occ::kRuns> shaders;  // the kernels before csRuns
    std::array<jage::rhi::PipelineHandle, rn::occ::kRuns> pipelines;
    explicit Walked(jage::rhi::Device& d) : dev(d) {}
    ~Walked() { for (const auto p : pipelines) if (p.valid()) dev.destroy(p); }
    bool build() {
        for (std::uint32_t k = 0; k < rn::occ::kRuns; ++k) {
            std::string error;
            if (!rn::build_shader(dev, "occlusion.slang", rn::occ::kKernels[k], jage::rhi::ShaderStage::Compute, shaders[k], error)) { std::printf("    %s\n", error.c_str()); return false; }
            jage::rhi::ComputePipelineDesc desc;
            desc.compute = shaders[k].object.get();
            desc.name = rn::occ::kKernels[k];
            pipelines[k] = dev.create_compute_pipeline(desc);
            if (!pipelines[k].valid()) return false;
            // more would leave the browsers, whose stage binds eight, without the test
            const auto bound = std::count_if(shaders[k].bindings.begin(), shaders[k].bindings.end(), [](const auto& b) { return b.kind == jage::rhi::BindingKind::StorageBuffer; });
            std::printf("    %s binds %td storage buffers\n", rn::occ::kKernels[k], bound);
            if (bound > static_cast<std::ptrdiff_t>(rn::occ::kMostBuffers)) return false;
        }
        return true;
    }
    static std::uint32_t bits(float v) { return std::bit_cast<std::uint32_t>(v); }
    // `hidden` and `left_out` say of a record that its box lies behind the depth and that it is no occluder; a tagged entry fades and carries its place
    template <class Hidden, class LeftOut>
    bool check(const char* what, const std::vector<std::uint32_t>& lengths, bool tagged, Hidden&& hidden, LeftOut&& left_out) {
        namespace r = jage::rhi;
        namespace occ = rn::occ;
        const auto lists = static_cast<std::uint32_t>(lengths.size());
        const auto occluder = [](std::uint32_t k) { return k % 5 != 3; };
        const auto tested = [](std::uint32_t k) { return k % 5 != 4; };
        Words table, places, source;
        std::uint32_t total = 0;
        const std::uint32_t entries_at = (kFirstRecord + kRecords * 15) * 2;
        for (std::uint32_t k = 0; k < lists; ++k) {
            // every second list takes its count from the arguments of a cull on the device and may hold fewer entries than its place
            places.push_back(total);
            table.insert(table.end(), {entries_at + total, k % 2 != 0 ? k | occ::kFromArgs : lengths[k], total, (occluder(k) ? occ::kBucketOccluder : 0u) | (tested(k) ? occ::kBucketTested : 0u), 36 + k, 7 * k, 3 * k, 0});
            source.insert(source.end(), {36, lengths[k], 0, 0, 0});
            total += std::max(1u, lengths[k] + (k % 2 != 0 ? 200u : 0u));
        }
        const std::size_t region = static_cast<std::size_t>(total) * 2, first = static_cast<std::size_t>(entries_at) * 2;
        Words store(first + region * 4, kFill);
        std::fill_n(store.begin(), first, 0u);
        for (std::uint32_t i = 0; i < kRecords; ++i) {
            std::uint32_t* rec = store.data() + (kFirstRecord + i * 15) * 4;
            rec[50] = left_out(i) ? 0x10u : 0u;
            const float z = hidden(i) ? 0.8f : 0.1f;
            for (int a = 0; a < 2; ++a) { rec[52 + a] = bits(-0.5f); rec[56 + a] = bits(0.5f); }
            rec[54] = bits(z);
            rec[58] = bits(z + 0.1f);
        }
        const auto record = [](std::uint32_t i) { return i * 37 % kRecords; };
        const auto entry = [&](std::uint32_t i) { return std::array{(kFirstRecord + record(i) * 15) | (((i >> 10) & 7u) << 29), tagged ? i + 1 : 0u}; };
        for (std::uint32_t k = 0; k < lists; ++k)
            for (std::uint32_t i = 0; i < lengths[k]; ++i) { const auto e = entry(i); std::copy(e.begin(), e.end(), store.begin() + static_cast<std::ptrdiff_t>(first + (places[k] + std::size_t{i}) * 2)); }
        // the walk of one loop
        Words want(region * 3, kFill), want_args(lists * std::size_t{3 * occ::kArgWords + occ::kCountWords}, kFill), want_stamps(kRecords, 0);
        for (std::uint32_t k = 0; k < lists; ++k) {
            std::array<std::uint32_t, 3> at{};
            std::uint32_t newcomers = 0;
            for (std::uint32_t i = 0; i < lengths[k]; ++i) {
                const auto e = entry(i);
                const auto put = [&](std::uint32_t phase) { std::copy(e.begin(), e.end(), want.begin() + static_cast<std::ptrdiff_t>(region * phase + (places[k] + std::size_t{at[phase]++}) * 2)); };
                const bool one = occluder(k) && !tagged && !left_out(record(i)), drawn = !tested(k) || !hidden(record(i));
                if (one) put(0);
                put(drawn ? 1u : 2u);
                if (drawn && !one) ++newcomers;
                if (drawn) want_stamps[record(i)] = 5;
            }
            const auto args = [&](std::uint32_t phase) { const std::uint32_t a[] = {36 + k, at[phase], 7 * k, 3 * k, 0}; std::copy(std::begin(a), std::end(a), want_args.begin() + (std::ptrdiff_t{phase} * lists + k) * occ::kArgWords); };
            for (std::uint32_t phase = 0; phase < 3; ++phase) args(phase);
            const std::uint32_t c[] = {lengths[k], at[1], at[2], newcomers};
            std::copy(std::begin(c), std::end(c), want_args.begin() + std::ptrdiff_t{lists} * 3 * occ::kArgWords + std::ptrdiff_t{k} * occ::kCountWords);
        }
        // the kernels' walk
        occ::ListWalk walk;
        occ::cut_steps(walk, table, places, total);
        const std::vector<float> depth(64 * 64, 0.5f);
        const std::vector<float> pyramid = rn::depth_pyramid_cpu(depth, 64, 64);
        const rn::DepthPyramidInfo info = rn::depth_pyramid_info(rn::depth_pyramid_layout(64, 64));
        Words frame(occ::kFWords, 0);
        for (const std::uint32_t i : {0u, 5u, 10u, 15u}) frame[occ::kFMatrix + i] = bits(1.0f);
        frame[occ::kFWidth] = frame[occ::kFHeight] = 64;
        frame[occ::kFFlags] = occ::kFlagCut | occ::kFlagCulledList;
        frame[occ::kFArgsB] = lists;
        frame[occ::kFRecordStep] = kFirstRecord;
        frame[occ::kFStamp] = 5;
        frame[occ::kFHistory] = kRecords;
        frame[occ::kFListA] = entries_at + total;
        frame[occ::kFListB] = entries_at + 2 * total;
        frame[occ::kFListC] = entries_at + 3 * total;
        frame[occ::kFCounts] = lists * 3 * occ::kArgWords;
        frame[occ::kFWork] = static_cast<std::uint32_t>(want_args.size());
        frame[occ::kFOccluderPixels] = bits(1.0f);
        frame[occ::kFMaxLevel] = rn::kMaxDepthPyramidLevels - 1;
        std::memcpy(frame.data() + occ::kFPyramid, &info, sizeof info);
        using State = r::ResourceState;
        std::vector<r::BufferHandle> made;
        const auto buffer = [&](std::string_view name, const void* data, std::size_t bytes) {
            made.push_back(dev.create_buffer({bytes, r::BufferUsage::Storage | r::BufferUsage::CopySource, r::MemoryKind::Device, name}, {static_cast<const std::uint8_t*>(data), bytes}));
            return made.back();
        };
        const auto words = [&](std::string_view name, const Words& w) { return buffer(name, w.data(), w.size() * 4); };
        // the walk's own words lie behind the arguments and counts
        const auto lists_buffer = words("walk-store", store), args_buffer = words("walk-args", Words(want_args.size() + static_cast<std::size_t>(occ::walk_bytes(walk.slots) / 4), kFill)), stamps = words("walk-stamps", Words(kRecords, 0));
        const std::pair<std::string_view, r::BufferHandle> named[] = {
            {"gOccFrame", words("walk-frame", frame)}, {"gOccBuckets", words("walk-table", table)}, {"gOccSourceArgs", words("walk-source", source)},
            {"gOccHistory", words("walk-last", Words(kRecords, 0))}, {"gOccPyramid", buffer("walk-pyramid", pyramid.data(), pyramid.size() * 4)},
            {"gOccStore", lists_buffer}, {"gOccArgs", args_buffer}, {"gOccHistoryOut", stamps}};
        const std::uint64_t sizes[] = {region * 12, want_args.size() * 4, want_stamps.size() * 4};
        const auto readback = dev.create_buffer({sizes[0] + sizes[1] + sizes[2], r::BufferUsage::CopyDest, r::MemoryKind::Readback, "walk-readback"});
        auto* list = dev.create_command_list(r::QueueType::Graphics, "walk");
        list->begin();
        const auto barriers = [&](State from, State to) {
            const r::BufferBarrier all[] = {{lists_buffer, from, to}, {args_buffer, from, to}, {stamps, from, to}};
            list->barrier({}, all);
        };
        barriers(State::Common, State::ShaderWrite);
        r::ComputePassDesc pass;
        pass.name = "walk";
        list->begin_compute_pass(pass);
        const auto run = [&](occ::Kernel kernel, const occ::WalkPush& push) {
            list->set_pipeline(pipelines[kernel]);
            for (const auto& binding : shaders[kernel].bindings)
                for (const auto& [name, handle] : named) if (binding.name == name) list->set_parameter_buffer(r::BindingKind::StorageBuffer, binding.slot, handle, 0);
            occ::dispatch_rows(*list, push);
            barriers(State::ShaderWrite, State::ShaderWrite);
        };
        for (const bool test : {false, true}) {
            run(test ? occ::kTest : occ::kSelect, {walk.at, walk.groups(), walk.slots, 0});
            occ::place_steps(walk, test, run);
        }
        list->end_compute_pass();
        barriers(State::ShaderWrite, State::CopySource);
        list->copy_buffer(lists_buffer, (first + region) * 4, readback, 0, sizes[0]);
        list->copy_buffer(args_buffer, 0, readback, sizes[0], sizes[1]);
        list->copy_buffer(stamps, 0, readback, sizes[0] + sizes[1], sizes[2]);
        list->end();
        r::CommandList* submitted[] = {list};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, submitted));
        const auto* data = static_cast<const std::uint32_t*>(dev.map(readback));
        bool same = data != nullptr;
        if (data != nullptr) {
            const Words* parts[] = {&want, &want_args, &want_stamps};
            const char* const parts_of[] = {"the lists", "the arguments and counts", "the stamps"};
            for (std::size_t i = 0; i < 3; ++i, data += parts[i - 1]->size()) {
                const auto apart = static_cast<std::size_t>(std::mismatch(parts[i]->begin(), parts[i]->end(), data).first - parts[i]->begin());
                if (apart == parts[i]->size()) continue;
                std::printf("    %s%s: %s differ at word %zu of %zu: %08x, not %08x\n", what, tagged ? ", fading" : "", parts_of[i], apart, parts[i]->size(), data[apart], (*parts[i])[apart]);
                same = false;
            }
            dev.unmap(readback);
        }
        dev.destroy_command_list(list);
        for (const auto handle : made) dev.destroy(handle);
        dev.destroy(readback);
        std::printf("    %s%s: %u lists, %u entries, %u steps, %u of them placed later: %s\n", what, tagged ? ", fading" : "", lists, total, walk.groups(), walk.slots, same ? "in order" : "WRONG");
        return same;
    }
};
}  // namespace

JAGE_TEST(occlusiongpu, every_list_keeps_its_order_whatever_the_test_hides_from_no_entry_to_two_million) {
    auto dev = jage::test::try_create_native_device("jage-occlusion-walk", true);
    if (!jage::test::require_graphics_device(dev, "occlusion") || !rn::occlusion_capable(dev->capabilities())) return;
    Walked walked(*dev);
    const bool built = walked.build();
    JAGE_CHECK(built);
    if (!built) return;
    const auto never = [](std::uint32_t) { return false; };
    const auto always = [](std::uint32_t) { return true; };
    const auto second = [](std::uint32_t i) { return i % 2 != 0; };
    const auto pairs = [](std::uint32_t i) { return i / 2 % 2 != 0; };
    const auto some = [](std::uint32_t i) { return (i * 2654435761u >> 24) < 90; };
    const std::vector<std::uint32_t> few{0, 1, 127, 128, 129, 6000, 0, 20, 257, 128}, one{100}, none{0};
    for (const bool tagged : {false, true}) {
        JAGE_CHECK(walked.check("nothing hidden", few, tagged, never, never));
        JAGE_CHECK(walked.check("everything hidden", few, tagged, always, always));
        JAGE_CHECK(walked.check("every second hidden", few, tagged, second, pairs));
        JAGE_CHECK(walked.check("some hidden", few, tagged, some, second));
    }
    // lists of one step need no words, a longer one 190 bytes a thousand entries
    JAGE_CHECK(rn::occ::walk_bytes(0) == 0 && rn::occ::walk_bytes(47) == 1136 && rn::occ::walk_bytes(782) == 18832 && rn::occ::walk_bytes(16407) == 394824);
    JAGE_CHECK(walked.check("one short list", one, false, second, pairs));
    JAGE_CHECK(walked.check("one empty list", none, false, second, pairs));
    JAGE_CHECK(walked.check("500 short lists", std::vector<std::uint32_t>(500, 20), true, some, second));
    // 100 000 entries take a second level of sums, two million a third and a second row of groups
    JAGE_CHECK(walked.check("100 000 entries", {3, 100000, 200}, true, second, pairs));
    if (dev->capabilities().max_storage_range >= (96ull << 20)) JAGE_CHECK(walked.check("two million entries", {300, 2100000, 5}, true, some, second));
}

// 1500 boxes of one mesh and material are lists of a dozen steps: the camera, the shadow views and the prepass's own test leave out what is hidden
// and keep the cull's order for the rest.
JAGE_TEST(occlusiongpu, lists_of_many_steps_keep_the_culls_order_in_the_camera_the_shadow_views_and_the_prepass) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    for (const std::uint32_t msaa : {1u, 4u}) {
        const rn::CullStage stage = msaa == 4 && rn::gpu_cull_capable(dev->capabilities()) ? rn::CullStage::Gpu : rn::CullStage::Cpu;
        Scene on, off;
        on.crowd = off.crowd = 1500;
        JAGE_CHECK(on.build(*dev, msaa, error) && off.build(*dev, msaa, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::RenderSettings s_on = settings_for(rn::Occlusion::On, stage), s_off = settings_for(rn::Occlusion::Off, stage);
        s_on.occlusion_shadows = s_on.occlusion_depth_normals = rn::Occlusion::On;
        s_on.sun_shadow_cache = s_off.sun_shadow_cache = false;
        s_on.depth_normals_prepass = s_off.depth_normals_prepass = true;
        s_on.ambient_occlusion = s_off.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        std::uint64_t hash = 0xCBF29CE484222325ull;
        std::size_t longest = 0, hidden = 0, shadow_hidden = 0, depth_hidden = 0;
        for (const std::uint32_t f : {0u, 1u, 5u, 6u}) {
            on.pose(f);
            off.pose(f);
            std::vector<std::uint8_t> a, b;
            std::vector<std::uint32_t> flat;
            std::vector<rn::Renderer::OcclusionList> lists;
            std::vector<std::vector<std::uint32_t>> shadows;
            JAGE_CHECK(on.r->render_to_image(on.world, s_on, a, error) && off.r->render_to_image(off.world, s_off, b, error));
            JAGE_CHECK(pixels_apart(a, b) == 0);
            JAGE_CHECK(on.r->cull_lists(flat, error) && on.r->occlusion_lists(lists, error, &shadows));
            JAGE_CHECK(on.r->stats().occlusion_shadows && on.r->stats().occlusion_depth_normals && on.r->stats().occlusion_depth_normals_own == (msaa > 1));
            // the cull's lists: {view, key, count, index count}, then the entries
            std::vector<std::vector<std::uint32_t>> camera, light;
            for (std::size_t at = 0; at + 4 <= flat.size(); at += 4 + std::size_t{flat[at + 2]} * 2) {
                std::vector<std::uint32_t>& to = (flat[at] == 0 ? camera : light).emplace_back();
                for (std::size_t e = 0; e < flat[at + 2]; ++e) to.push_back(flat[at + 4 + e * 2] & rn::kVisibleIndex);
            }
            // the entries of a list the cull made, in its order; the entries it left out
            const auto left_out = [&](const std::vector<std::vector<std::uint32_t>>& made, const std::vector<std::uint32_t>& kept) {
                std::size_t least = ~std::size_t{0};
                for (const auto& all : made) {
                    std::size_t at = 0;
                    for (const std::uint32_t slot : all) if (at < kept.size() && kept[at] == slot) ++at;
                    if (at == kept.size()) least = std::min(least, all.size() - kept.size());
                }
                for (const std::uint32_t slot : kept) hash = (hash ^ slot) * 0x100000001B3ull;
                return least;
            };
            for (const auto& l : camera) longest = std::max(longest, l.size());
            for (const rn::Renderer::OcclusionList& l : lists) {
                const std::size_t one = left_out(camera, l.phase_a), two = left_out(camera, l.phase_b), depth = left_out(camera, l.depth);
                JAGE_CHECK(one != ~std::size_t{0} && two != ~std::size_t{0} && depth != ~std::size_t{0});
                if (l.phase_b.size() > 128) { hidden += two; depth_hidden += depth; }
            }
            for (const auto& l : shadows) {
                const std::size_t apart = left_out(light, l);
                JAGE_CHECK(apart != ~std::size_t{0});
                if (l.size() > 128) shadow_hidden += apart;
            }
        }
        std::printf("    msaa %u, %s stage: longest list %zu, hidden %zu, in the shadow views %zu, in the prepass %zu, lists %016llx\n", msaa, stage == rn::CullStage::Gpu ? "gpu" : "cpu", longest, hidden,
                    shadow_hidden, depth_hidden, static_cast<unsigned long long>(hash));
        JAGE_CHECK(longest > 1024 && hidden >= 4 * 700 && depth_hidden >= 4 * 700 && shadow_hidden > 0);
        // what one group a list wrote for the same frames, read back on Metal
        if (dev->capabilities().backend == jage::rhi::Backend::Metal) JAGE_CHECK(hash == (msaa == 1 ? 0xF0D30DFA8EA90E8Cull : 0x230F0ED377E369DAull));
        const auto uses = dev->memory_by_name();
        const auto args = std::find_if(uses.begin(), uses.end(), [](const jage::rhi::MemoryUse& u) { return u.name == "occlusion-args" && !u.deferred; });
        JAGE_CHECK(uses.empty() || (args != uses.end() && args->bytes <= 64 * 1024));
    }
}

JAGE_TEST(occlusiongpu, the_census_asks_occlusions_stages_without_a_frame) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    namespace p = jage::platform;
    std::string error;
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    const jage::test::TempDir log_tmp_1("occlusion-census");
    const std::string log = log_tmp_1.child("file.txt");
    jage::shaders::set_request_log(log);
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    settings.occlusion = rn::Occlusion::Auto;
    JAGE_CHECK(r.census(settings, rn::ShaderCensus{}) > 0);
    jage::shaders::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    (void)p::remove_file(log);
    // a device that refuses occlusion asks none of its stages: the census of the off state
    if (const std::string why = rn::feature_refusal(dev->capabilities(), "culling.occlusion"); !why.empty()) {
        std::printf("    %s: the census asks none of its stages\n", why.c_str());
        JAGE_CHECK(text.find("occlusion") == std::string::npos);
        return;
    }
    for (const char* entry : {"csSelect", "csTest", "csSums", "csPlace", "csRuns", "csFroxels"}) JAGE_CHECK(text.find(std::string("occlusion.slang\t") + entry + "\t") != std::string::npos);
    for (const char* entry : {"fsOccluder", "fsOccluded"}) JAGE_CHECK(text.find(std::string("occlusion_prepass.slang\t") + entry + "\t") != std::string::npos);
    for (const char* entry : {"vsReceivers", "fsReceivers"}) JAGE_CHECK(text.find(std::string("occlusion_receivers.slang\t") + entry + "\t") != std::string::npos);
    JAGE_CHECK(text.find("occlusion_view.slang\tfsPyramidView\t") != std::string::npos);
    for (const char* entry : {"csFromDepth", "csFromLevel", "csFromSamples"}) JAGE_CHECK(text.find(std::string("depth_pyramid_build.slang\t") + entry + "\t") != std::string::npos);
    // a project with occlusion off asks none of them
    jage::shaders::set_request_log(log);
    settings.occlusion = rn::Occlusion::Off;
    (void)r.census(settings, rn::ShaderCensus{});
    jage::shaders::set_request_log("");
    text.clear();
    (void)p::read_text(log, text);
    (void)p::remove_file(log);
    // the plants' stage makes all its kernels at once, the block test among them
    for (std::size_t at = text.find("occlusion"); at != std::string::npos; at = text.find("occlusion", at + 1)) JAGE_CHECK(text.substr(at).starts_with("occlusion.slang\tcsVegVisibility\t"));
}

JAGE_TEST(occlusiongpu, the_acceptance_scenes_draw_the_same_with_occlusion_on_turning_inside_a_house_and_among_the_occluders) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    struct Case { const char* name; rn::HlodLayout layout; rn::HlodCamera camera; std::uint32_t instances; float extent; bool occluders; std::uint32_t frames; };
    const Case cases[] = {
        {"turn", rn::HlodLayout::City, rn::HlodCamera::Turn, 2000, 4096, false, 30},
        {"box", rn::HlodLayout::Scatter, rn::HlodCamera::Box, 2000, 1024, false, 3},
        {"open", rn::HlodLayout::Scatter, rn::HlodCamera::Open, 2000, 1024, false, 3},
        {"room", rn::HlodLayout::Chapter, rn::HlodCamera::Room, 3000, 1024, true, 3},
        {"window", rn::HlodLayout::Chapter, rn::HlodCamera::Window, 3000, 1024, true, 3},
        {"forest", rn::HlodLayout::Chapter, rn::HlodCamera::Forest, 3000, 1024, true, 3},
        {"above", rn::HlodLayout::Chapter, rn::HlodCamera::Above, 3000, 1024, true, 3},
    };
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev->capabilities())) stages.push_back(rn::CullStage::Gpu);
    const bool san = jage::test::sanitized();
    std::string error;
    // Share the Chapter world (4,600 distinct meshes) across its four cameras and both stages: only the camera pose changes.
    rn::Renderer chapter_r(*dev);
    ecs::World chapter_w;
    rn::HlodScene chapter_h;
    bool chapter_built = false;
    for (const Case& c : cases) {
        const std::uint32_t frames = san ? (c.camera == rn::HlodCamera::Turn ? 4u : 2u) : c.frames;
        rn::HlodSceneSpec spec;
        spec.instances = c.instances; spec.extent = c.extent; spec.layout = c.layout; spec.camera = c.camera; spec.occluders = c.occluders; spec.bake = false;
        rn::RenderSettings base = rn::hlod_scene_settings(320, 180);
        base.hlod = false;
        std::unique_ptr<rn::Renderer> own_r;
        ecs::World own_w;
        rn::HlodScene own_h;
        rn::Renderer* r = nullptr;
        ecs::World* w = nullptr;
        rn::HlodScene* h = nullptr;
        if (c.layout == rn::HlodLayout::Chapter) {
            if (!chapter_built) {
                JAGE_CHECK(chapter_r.init(error));
                JAGE_CHECK(rn::build_hlod_scene(chapter_r, chapter_w, spec, base, chapter_h, error));
                chapter_built = true;
            }
            r = &chapter_r; w = &chapter_w; h = &chapter_h;
        } else if (c.camera != rn::HlodCamera::Turn) {
            own_r = std::make_unique<rn::Renderer>(*dev);
            JAGE_CHECK(own_r->init(error));
            JAGE_CHECK(rn::build_hlod_scene(*own_r, own_w, spec, base, own_h, error));
            r = own_r.get(); w = &own_w; h = &own_h;
        }
        for (const rn::CullStage stage : stages) {
            rn::RenderSettings s = base;
            s.cull_stage = stage;
            const auto set_pose = [](ecs::World& target_w, const rn::HlodScene& target_h, const rn::HlodCameraPose& pose) {
                jage::scene::Transform* tr = target_w.get<jage::scene::Transform>(target_h.camera);
                tr->position = {pose.x, pose.y, pose.z};
                tr->rotation = rn::quat_from_euler_degrees(pose.pitch, pose.yaw, 0);
                target_w.advance_tick();
            };
            std::uint64_t culled = 0;
            std::size_t differing = 0;
            if (c.camera == rn::HlodCamera::Turn) {
                // Keep separate on/off renderers for a turning camera so temporal adaptation starts identically.
                rn::Renderer on(*dev), off(*dev);
                JAGE_CHECK(on.init(error) && off.init(error));
                ecs::World won, woff;
                rn::HlodScene hon, hoff;
                JAGE_CHECK(rn::build_hlod_scene(on, won, spec, s, hon, error) && rn::build_hlod_scene(off, woff, spec, s, hoff, error));
                for (std::uint32_t f = 0; f < frames; ++f) {
                    const rn::HlodCameraPose pose = rn::hlod_scene_camera(spec, f + 1);
                    set_pose(won, hon, pose);
                    set_pose(woff, hoff, pose);
                    std::vector<std::uint8_t> a, b;
                    s.occlusion = rn::Occlusion::On;
                    JAGE_CHECK(on.render_to_image(won, s, a, error));
                    JAGE_CHECK(on.stats().occlusion);
                    culled += on.stats().occlusion_culled;
                    s.occlusion = rn::Occlusion::Off;
                    JAGE_CHECK(off.render_to_image(woff, s, b, error));
                    const std::size_t apart = pixels_apart(a, b);
                    if (apart != 0) { ++differing; std::printf("    %s frame %u: %zu pixels apart\n", c.name, f, apart); }
                }
            } else {
                set_pose(*w, *h, rn::hlod_scene_camera(spec, 0));
                std::vector<std::uint8_t> b;
                s.occlusion = rn::Occlusion::Off;
                JAGE_CHECK(r->render_to_image(*w, s, b, error));
                r->cut_camera();
                for (std::uint32_t f = 0; f < frames; ++f) {
                    std::vector<std::uint8_t> a;
                    s.occlusion = rn::Occlusion::On;
                    JAGE_CHECK(r->render_to_image(*w, s, a, error));
                    JAGE_CHECK(r->stats().occlusion);
                    culled += r->stats().occlusion_culled;
                    const std::size_t apart = pixels_apart(a, b);
                    if (apart != 0) { ++differing; std::printf("    %s frame %u: %zu pixels apart\n", c.name, f, apart); }
                }
            }
            std::printf("    %s, %s stage: %llu entries culled over %u frames, %zu frames differing\n", c.name, stage == rn::CullStage::Gpu ? "gpu" : "cpu", static_cast<unsigned long long>(culled), frames, differing);
            JAGE_CHECK(differing == 0);
            if (c.camera == rn::HlodCamera::Box || c.camera == rn::HlodCamera::Room) JAGE_CHECK(culled > 0);
        }
    }
}

JAGE_TEST(occlusiongpu, auto_pauses_a_camera_that_hides_little_and_keeps_culling_one_that_hides_much) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    if (rn::refusal_test::skips(*dev, "culling.occlusion")) return;
    std::string error;
    struct Case { const char* name; rn::HlodLayout layout; rn::HlodCamera camera; bool occluders; bool paused; std::uint32_t instances; };
    for (const Case& c : {Case{"open", rn::HlodLayout::Scatter, rn::HlodCamera::Open, false, true, 12000}, Case{"room", rn::HlodLayout::Chapter, rn::HlodCamera::Room, true, false, 20000}}) {
        rn::HlodSceneSpec spec;
        spec.instances = c.instances; spec.extent = 2048; spec.layout = c.layout; spec.camera = c.camera; spec.occluders = c.occluders; spec.bake = false;
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error));
        ecs::World w;
        rn::HlodScene h;
        rn::RenderSettings s = rn::hlod_scene_settings(640, 360);
        s.hlod = false;
        s.cull_stage = rn::CullStage::Cpu;
        JAGE_CHECK(rn::build_hlod_scene(r, w, spec, s, h, error));
        std::vector<std::uint8_t> b;
        s.occlusion = rn::Occlusion::Off;
        JAGE_CHECK(r.render_to_image(w, s, b, error));
        r.cut_camera();
        std::uint32_t paused = 0, culling = 0;
        std::uint64_t culled_triangles = 0;
        for (std::uint32_t f = 0; f < 6; ++f) {
            std::vector<std::uint8_t> a;
            s.occlusion = rn::Occlusion::Auto;
            JAGE_CHECK(r.render_to_image(w, s, a, error));
            paused += r.stats().occlusion_paused ? 1 : 0;
            culling += r.stats().occlusion ? 1 : 0;
            culled_triangles = std::max<std::uint64_t>(culled_triangles, r.stats().occlusion_culled_triangles);
            JAGE_CHECK(pixels_apart(a, b) == 0);
        }
        std::printf("    %s: %u of 6 frames culled, %u paused, at most %llu triangles culled\n", c.name, culling, paused, static_cast<unsigned long long>(culled_triangles));
        if (c.paused) JAGE_CHECK(culling == 1 && paused == 5);
        else JAGE_CHECK(culling == 6 && paused == 0 && culled_triangles >= rn::kOcclusionAutoTriangles);
    }
}

namespace {
struct RefusalCapture {
    std::vector<std::string> lines;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Info && d.message.find(" on this device (") != std::string::npos) static_cast<RefusalCapture*>(user)->lines.emplace_back(d.message);
    }
};
}  // namespace

// A device that refuses occlusion, the GPU cull stage or the scene clipmap logs each refusal once over frames; one that runs them logs none.
JAGE_TEST(occlusiongpu, a_refused_feature_logs_its_line_once_and_a_device_that_runs_it_none) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("occlusion-tests", true);
    if (!jage::test::require_graphics_device(dev, "occlusion culling")) return;
    std::string error;
    Scene sc;
    JAGE_CHECK(sc.build(*dev, 1, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::RenderSettings s = settings_for(rn::Occlusion::On, rn::CullStage::Gpu);
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    s.dynamic_gi = true;
    RefusalCapture cap;
    jage::core::set_diagnostic_sink(&RefusalCapture::sink, &cap);
    std::vector<std::uint8_t> img;
    for (std::uint32_t f = 0; f < 3; ++f) {
        sc.pose(f);
        JAGE_CHECK(sc.r->render_to_image(sc.world, s, img, error));
    }
    jage::test::install_sink();
    std::size_t refused = 0;
    for (const std::string_view key : {"culling.occlusion", "culling.stage", "gi.scene_clipmap"}) {
        const std::string line = rn::feature_refusal(dev->capabilities(), key);
        if (line.empty()) continue;
        ++refused;
        std::printf("    %s\n", line.c_str());
        JAGE_CHECK(std::count(cap.lines.begin(), cap.lines.end(), line) == 1);
    }
    std::printf("    %zu refusals, %zu lines over 3 frames\n", refused, cap.lines.size());
    JAGE_CHECK(cap.lines.size() == refused);
}
