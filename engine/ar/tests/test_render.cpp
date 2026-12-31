// The AR camera through the renderer (manual 40): the recorded image behind the scene in each display rotation against a reference per
// backend, the scene's projection meeting that image, the frame drawn being the frame posed, and the light estimate's scale.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#endif

namespace ar = jage::ar;
namespace rn = jage::renderer;

namespace {
const std::string kFixture = std::string(JAGE_AR_FIXTURES) + "/orbit.jagear";

// A world replaying the fixture with an ArCamera entity, stepped until the session shows a frame.
struct Replay {
    jage::ecs::World w;
    jage::sim::Simulation sim{w, 60};
    jage::ecs::Entity session{}, camera{};
    Replay() {
        ar::link_ar_components();
        session = w.create<ar::ArSession>();
        w.get<ar::ArSession>(session)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(session)->recording = jage::schema::intern(kFixture);
        camera = w.create<jage::scene::Transform, rn::Camera, ar::ArCamera>();
        w.get<rn::Camera>(camera)->msaa = 1;
        while (w.get_read<ar::ArSession>(session)->frame < 1u) sim.run(1);
    }
};

// Independent of the lens: the point through the image's intrinsics in the sensor's orientation, then from the image into the view
// through the inverse of the background's corners. A back camera's image turns (1 - rotation) quarter turns clockwise onto the display.
bool image_pixel(const ar::Frame& f, std::uint32_t rotation, const ar::Vec3& world, double& x, double& y) {
    const ar::Vec3 d = ar::apply(ar::inverse(f.camera), world);
    if (d.z > -1e-3f) return false;
    const auto D = [](float v) { return static_cast<double>(v); };
    double xs = D(d.x), ys = D(d.y);
    for (std::uint32_t k = 0; k < ((5u - rotation) & 3u); ++k) {
        const double t = xs;
        xs = -ys;
        ys = t;
    }
    const ar::Intrinsics& k = f.texture_intrinsics;
    const double depth = -static_cast<double>(d.z);
    const double u = (D(k.cx) + D(k.fx) * xs / depth) / k.width, v = (D(k.cy) - D(k.fy) * ys / depth) / k.height;
    const ar::Vec2* c = f.background.uv;
    const double ax = D(c[1].x) - D(c[0].x), ay = D(c[1].y) - D(c[0].y), bx = D(c[2].x) - D(c[0].x), by = D(c[2].y) - D(c[0].y), det = ax * by - ay * bx;
    const double px = u - D(c[0].x), py = v - D(c[0].y);
    x = (px * by - py * bx) / det * f.view_width;
    y = (ax * py - ay * px) / det * f.view_height;
    return true;
}
}  // namespace

// Acceptance: through the ECS, the renderer's camera puts every tracked point where the camera image shows it (the reprojection error),
// in 1080p views at display rotations 0 to 3; without the lens's principal point offset it misses by more than 3 pixels.
JAGE_TEST(projection, the_scene_meets_the_camera_image_at_every_tracked_point_in_every_rotation) {
    const std::uint32_t sizes[2][2] = {{1080, 2400}, {2400, 1080}};
    for (std::uint32_t rotation = 0; rotation < 4; ++rotation) {
        Replay r;
        ar::Session* live = ar::session_of(r.w);
        JAGE_CHECK(live != nullptr);
        if (live == nullptr) return;
        const std::uint32_t vw = sizes[rotation & 1u][0], vh = sizes[rotation & 1u][1];
        live->set_display(rotation, vw, vh);
        double worst = 0, worst_centred = 0;
        std::uint32_t frames = 0, points = 0;
        for (int step = 0; step < 60 && r.w.get_read<ar::ArSession>(r.session)->state == ar::SessionState::Running; ++step) {
            r.sim.run(1);
            const ar::Frame& f = live->frame();
            if (f.tracking != ar::TrackingState::Tracking || !f.background.valid) continue;
            JAGE_CHECK(r.w.get_read<ar::ArCamera>(r.camera)->frame == f.index);
            const rn::Camera c = *r.w.get_read<rn::Camera>(r.camera);
            rn::Camera centred = c;
            centred.lens_offset = {0, 0};
            const rn::Mat4 m = rn::Extractor::world_matrix(r.w, r.camera);
            ++frames;
            for (const ar::FeaturePoint& p : live->points()) {
                double ix = 0, iy = 0;
                if (!image_pixel(f, rotation, p.position, ix, iy)) continue;
                ++points;
                const jage::schema::Vec3 at{p.position.x, p.position.y, p.position.z};
                const jage::schema::Vec3 v = rn::world_to_viewport_point(c, m, c.aspect, at);
                worst = std::max(worst, std::hypot(static_cast<double>(v.x) * vw - ix, static_cast<double>(v.y) * vh - iy));
                const jage::schema::Vec3 o = rn::world_to_viewport_point(centred, m, c.aspect, at);
                worst_centred = std::max(worst_centred, std::hypot(static_cast<double>(o.x) * vw - ix, static_cast<double>(o.y) * vh - iy));
            }
        }
        std::printf("    rotation %u, %ux%u: %u frames, %u points, reprojection %.4f px, %.1f px without the offset\n", rotation, vw, vh, frames, points, worst, worst_centred);
        JAGE_CHECK(frames > 10 && points > 50 && worst < 3 && worst_centred > 3);
    }
}

// Acceptance: the image the renderer draws is the one of the frame whose pose the camera has, and the frame's light estimate scales the
// scene's main light and ambient by ARCore's linear rule (gamma values raised to 2.2, the intensity over middle grey 0.18) until the camera turns it off.
JAGE_TEST(frame, the_image_drawn_is_the_frame_posed_and_its_light_estimate_scales_the_scene) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ar-frame-test", false, "AR frame rendering");
    if (!dev) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Replay r;
    rn::RenderSettings s;
    s.width = 36;
    s.height = 64;
    std::vector<std::uint8_t> image;
    for (int step = 0; step < 12; ++step) {
        r.sim.run(1);
        JAGE_CHECK(renderer.render_to_image(r.w, s, image, error));
        const ar::Session* live = ar::session_of(r.w);
        JAGE_CHECK(live != nullptr);
        if (live == nullptr) return;
        const ar::Frame& f = live->frame();
        const ar::ArCamera& a = *r.w.get_read<ar::ArCamera>(r.camera);
        JAGE_CHECK(renderer.background_stats().last_image == f.index && a.frame == f.index);
        if (f.tracking == ar::TrackingState::Tracking) {
            const jage::scene::Transform& t = *r.w.get_read<jage::scene::Transform>(r.camera);
            JAGE_CHECK(t.position.x == f.camera.position.x && t.position.y == f.camera.position.y && t.position.z == f.camera.position.z);
        }
        const rn::LightScale& scale = renderer.light_scale();
        const double intensity = std::pow(static_cast<double>(f.light.intensity), 2.2) / 0.18;
        const double want[3] = {std::pow(static_cast<double>(f.light.correction.x), 2.2) * intensity, intensity, std::pow(static_cast<double>(f.light.correction.z), 2.2) * intensity};
        JAGE_CHECK(f.light.valid && scale.on);
        for (std::size_t c = 0; c < 3; ++c) JAGE_CHECK(std::fabs(static_cast<double>(scale.rgb[c]) - want[c]) < 1e-5 * want[c]);
    }
    r.w.get<ar::ArCamera>(r.camera)->light_estimate = false;
    JAGE_CHECK(renderer.render_to_image(r.w, s, image, error) && !renderer.light_scale().on);
}

// Acceptance (manual 15, "Render scale"): under a scaled empty scene the caller's camera image equals the forward pass's at scale 1.
JAGE_TEST(frame, a_scaled_frame_leaves_the_camera_image_to_the_present_pass_at_the_full_size) {
    namespace rg = jage::rendergraph;
    namespace r = jage::rhi;
    const std::unique_ptr<r::Device> dev = jage::test::create_native_device("ar-scaled-frame-test", false, "AR scaled frame rendering");
    if (!dev) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Replay rp;
    rn::RenderSettings s;
    s.width = 54;
    s.height = 96;
    ar::Session* live = ar::session_of(rp.w);
    JAGE_CHECK(live != nullptr);
    if (live == nullptr) return;
    live->set_display(0, s.width, s.height);
    rp.sim.run(1);
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    const r::TextureHandle target = dev->create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(s.width * 4);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * s.height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev->create_buffer(rb);
    rg::Graph graph(*dev);
    r::ResourceState state = r::ResourceState::Common;
    // the player's present pass in small: the camera image first where the renderer left it, then the frame over it
    auto frame = [&](float scale, std::vector<std::uint8_t>& out, bool& deferred, std::uint32_t& scene_width) {
        rn::RenderSettings fs = s;
        fs.render_scale = scale;
        dev->begin_frame();
        graph.begin();
        const rg::TextureId t = graph.import_texture(target, state, "target");
        const rg::TextureId id = renderer.render_frame(rp.w, graph, fs);
        if (!id.valid()) { dev->end_frame(); return false; }
        deferred = renderer.frame_background_deferred();
        const r::TextureDesc fd = graph.texture_desc(id);
        scene_width = fd.width;
        rg::PassDesc p;
        p.name = "test-present";
        std::function<void(rg::PassContext&)> background = deferred ? renderer.frame_background(p, r::Format::RGBA8Unorm) : std::function<void(rg::PassContext&)>{};
        const rn::Renderer::PostProgram* program = renderer.fullscreen_program("present.slang", deferred ? "fsPresentOver" : "fsPresent", r::Format::RGBA8Unorm, 1,
                                                                               deferred ? rn::Renderer::Blend::Premultiplied : rn::Renderer::Blend::None, error);
        if (program == nullptr || (deferred && !background)) { dev->end_frame(); return false; }
        rg::PassAttachment a;
        a.texture = t;
        a.load = r::LoadOp::Clear;
        p.colors = {a};
        p.reads.push_back(rg::ResourceUse{id, rg::Access::ShaderRead});
        const r::PipelineHandle pipeline = rn::Renderer::pipeline_of(*program);
        const std::uint32_t sampler = renderer.sampler_index(true, false), w = s.width, h = s.height;
        const float source[2] = {static_cast<float>(fd.width), static_cast<float>(fd.height)};
        r::Device* d = dev.get();
        p.execute = [d, id, pipeline, sampler, w, h, sw = source[0], sh = source[1], background](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            if (background) background(ctx);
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
        if (!graph.compile()) { dev->end_frame(); return false; }
        graph.execute();
        dev->end_frame();
        dev->wait_idle();
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "readback");
        cl->begin();
        cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
        if (bytes == nullptr) return false;
        out.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::uint32_t y = 0; y < h; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * w * 4, bytes + static_cast<std::size_t>(y) * pitch, static_cast<std::size_t>(w) * 4);
        dev->unmap(readback);
        return true;
    };
    std::vector<std::uint8_t> full, scaled;
    bool deferred_full = true, deferred_scaled = false;
    std::uint32_t width_full = 0, width_scaled = 0;
    JAGE_CHECK(frame(1.0f, full, deferred_full, width_full));
    JAGE_CHECK(frame(0.5f, scaled, deferred_scaled, width_scaled));
    JAGE_CHECK(!deferred_full && deferred_scaled && width_full == s.width && width_scaled == s.width / 2);
    int largest = 0;
    for (std::size_t i = 0; i < full.size() && full.size() == scaled.size(); ++i) largest = std::max(largest, std::abs(static_cast<int>(full[i]) - static_cast<int>(scaled[i])));
    std::printf("    the camera image under the half-size frame against the forward pass's at scale 1: largest byte difference %d\n", largest);
    JAGE_CHECK(full.size() == scaled.size() && !full.empty() && largest <= 2);
    s.encoded_float_target = true;
    s.output_headroom = 1.0f;
    JAGE_CHECK(frame(0.5f, scaled, deferred_scaled, width_scaled));
    JAGE_CHECK(!deferred_scaled && width_scaled == s.width / 2);
    dev->wait_idle();
    graph.release();
    dev->destroy(target);
    dev->destroy(readback);
}

// An alpha-to-coverage cutout writes alpha below 1 on its edge, which the caller would read as coverage over the camera image: a scaled
// frame at MSAA 4x with such a cutout keeps the image in its own forward pass, one with the same cutout without the flag hands it over.
JAGE_TEST(frame, a_scaled_frame_with_an_alpha_to_coverage_cutout_keeps_the_camera_image) {
    namespace rg = jage::rendergraph;
    namespace r = jage::rhi;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    const std::unique_ptr<r::Device> dev = jage::test::create_native_device("ar-coverage-frame-test", false, "AR scaled frame rendering");
    if (!dev) return;
    if (r::supported_samples(dev->capabilities(), 4) != 4) { std::printf("    the device has no 4-sample targets: skipped\n"); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 1, 1, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("ar/coverage-quad", q.vertices, q.indices);
    // an unlit cutout whose alpha is the quad's u, clipped at 0.5, with or without alpha_to_mask
    const auto cutout = [&](bool mask) {
        sg::Graph g = sg::new_graph(mask ? "ar-coverage" : "ar-clip", sg::TargetMaterial::Unlit);
        std::string e, c, uv, split, alpha, base;
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), e) && sg::set_target(g, "alpha_clip", json::Value(true), e) && sg::set_target(g, "alpha_to_mask", json::Value(mask), e));
        JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, json::Value(json::Object{}), c, e) && sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, e) && sg::add_node(g, "Split", 0, 0, json::Value(json::Object{}), split, e));
        for (const int port : {1, 2, 3}) { json::Array one; one.push_back(sg::float_value(1)); JAGE_CHECK(sg::set_input(g, c, port, json::Value(std::move(one)), e)); }
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, e));
        JAGE_CHECK(sg::connect(g, c, 0, base, 0, e) && sg::connect(g, uv, 0, split, 0, e) && sg::connect(g, split, 1, alpha, 0, e));
        if (!e.empty()) std::printf("    graph: %s\n", e.c_str());
        const std::string ref = mask ? "ar/coverage" : "ar/clip";
        const json::Value m = sg::default_material(g, ref, ref);
        std::vector<std::string> issues;
        const std::uint32_t index = rn::add_graph_material(renderer.materials(), renderer.textures(), ref, g, ref, m, rn::MaterialTextureLoader{}, sg::GenerateOptions{}, issues);
        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        return index;
    };
    const std::uint32_t materials[2] = {cutout(false), cutout(true)};
    bool deferred[2] = {false, false};
    for (const bool mask : {false, true}) {
        Replay rp;
        rp.w.get<rn::Camera>(rp.camera)->msaa = 4;
        rn::RenderSettings s;
        s.width = 54;
        s.height = 96;
        s.msaa = 4;
        s.render_scale = 0.5f;
        ar::Session* live = ar::session_of(rp.w);
        JAGE_CHECK(live != nullptr);
        if (live == nullptr) return;
        live->set_display(0, s.width, s.height);
        // a tracking frame, whose pose the camera takes
        for (int step = 0; step < 120 && (step == 0 || live->frame().tracking != ar::TrackingState::Tracking); ++step) rp.sim.run(1);
        JAGE_CHECK(live->frame().tracking == ar::TrackingState::Tracking);
        // the quad 2 m ahead of the frame's camera pose, facing it, wide enough to fill the view
        const ar::Pose& pose = live->frame().camera;
        const ar::Vec3 ahead = ar::apply(pose, ar::Vec3{0, 0, -2});
        rn::link_renderer_components();
        const jage::ecs::Entity e = rp.w.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = rp.w.get<jage::scene::Transform>(e);
        t->position = {ahead.x, ahead.y, ahead.z};
        t->rotation = {pose.rotation.x, pose.rotation.y, pose.rotation.z, pose.rotation.w};
        t->scale = {8, 8, 1};
        rn::MeshRenderer* mr = rp.w.get<rn::MeshRenderer>(e);
        mr->mesh.id = 77001;
        mr->material.id = mask ? 77003 : 77002;
        renderer.bind_mesh(mr->mesh.id, quad);
        renderer.bind_material(mr->material.id, materials[mask ? 1 : 0]);
        rp.w.advance_tick();
        rg::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const rg::TextureId id = renderer.render_frame(rp.w, graph, s);
        JAGE_CHECK(id.valid());
        deferred[mask ? 1 : 0] = renderer.frame_background_deferred();
        std::printf("    %s: %u instances, %u visible, %u buckets, the camera image %s\n", mask ? "alpha_to_mask" : "alpha clip only", renderer.stats().instances, renderer.stats().visible, renderer.stats().buckets, deferred[mask ? 1 : 0] ? "handed to the caller" : "drawn by the forward pass");
        JAGE_CHECK(renderer.stats().visible >= 1);
        if (id.valid()) { graph.export_resource(id, r::ResourceState::ShaderRead); JAGE_CHECK(graph.compile()); graph.execute(); }
        dev->end_frame();
        dev->wait_idle();
        graph.release();
    }
    JAGE_CHECK(deferred[0] && !deferred[1]);
}

// Acceptance: the recording's image fills the view upright and cropped in display rotations 0 to 3, drawn in place of the sky,
// and only while the camera asks for it.
JAGE_TEST(background, the_recorded_image_fills_the_view_in_every_display_rotation) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ar-background-test", false, "AR background rendering");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    ar::link_ar_components();
    for (std::uint32_t rotation = 0; rotation < 4; ++rotation) {
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 60);
        const jage::ecs::Entity session = w.create<ar::ArSession>();
        w.get<ar::ArSession>(session)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(session)->recording = jage::schema::intern(kFixture);
        const jage::ecs::Entity camera = w.create<jage::scene::Transform, rn::Camera, ar::ArCamera>();
        w.get<rn::Camera>(camera)->msaa = 1;
        while (w.get_read<ar::ArSession>(session)->frame < 11u) sim.run(1);
        rn::RenderSettings s;
        s.width = (rotation & 1u) != 0 ? 96 : 54;
        s.height = (rotation & 1u) != 0 ? 54 : 96;
        ar::Session* live = ar::session_of(w);
        JAGE_CHECK(live != nullptr);
        if (live == nullptr) return;
        live->set_display(rotation, s.width, s.height);
        sim.run(1);
        const ar::Background& b = live->frame().background;
        JAGE_CHECK(b.valid && b.width == 16 && b.height == 12);
        std::vector<std::uint8_t> image, again, reference;
        const std::uint64_t drawn = r.background_stats().frames;
        JAGE_CHECK(r.render_to_image(w, s, image, error) && r.background_stats().frames == drawn + 1 && !r.stats().skybox);
        JAGE_CHECK(r.render_to_image(w, s, again, error) && image == again);
        char stem[32];
        (void)std::snprintf(stem, sizeof stem, "background-r%u", rotation);
        const std::string path = std::string(JAGE_AR_REFS) + "/" + stem + std::string(jage::rhi::reference_suffix(dev->capabilities().backend)) + ".rgba";
        if (jage::test::load_reference(path, image, reference, rn::owns_reference(dev->capabilities().backend))) {
            const std::size_t diff = jage::rhi::compare_reference(image, reference, 2);
            if (diff != 0) { std::printf("    %s: %zu bytes beyond two levels\n", path.c_str(), diff); jage::test::keep_actual(path, image); }
            JAGE_CHECK(diff == 0);
        }
        w.get<ar::ArCamera>(camera)->background = false;
        JAGE_CHECK(r.render_to_image(w, s, again, error) && r.background_stats().frames == drawn + 2 && again != image);
    }
}

// The camera image keeps its form while the worker makes the one the frame's new targets ask, one job a frame.
JAGE_TEST(background, the_camera_image_stays_while_the_frames_targets_change) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ar-background-forms", false, "AR background forms");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    for (const std::uint32_t msaa : {1u, 4u}) {
        Replay replay;
        replay.w.get<rn::Camera>(replay.camera)->msaa = msaa;
        rn::RenderSettings s;
        s.width = 54;
        s.height = 96;
        s.msaa = msaa;
        std::vector<std::uint8_t> before, px;
        for (int k = 0; k < 2; ++k) JAGE_CHECK(r.render_to_image(replay.w, s, before, error));
        r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        s.forward_targets = rn::ForwardTargets::Motion;
        int frames = 0, changed = 0;
        for (bool more = true; more; more = r.step_threaded_pipelines(), ++frames) {
            JAGE_CHECK(r.render_to_image(replay.w, s, px, error) && r.stats().dropped_loads == 0);
            changed += px == before ? 0 : 1;
        }
        std::printf("    msaa %u: %d frames, %d with another picture\n", msaa, frames, changed);
        JAGE_CHECK(frames > 1 && changed == 0 && r.stats().velocity && dev->gpu_errors() == 0u);
        r.set_threaded_pipelines(false);
    }
}

// Acceptance: Renderer::draw_camera_background draws an IOSurface-backed CVPixelBufferRef zero-copy with 0 uploads and clean release.
JAGE_TEST(background, metal_zero_copy_cvpixelbuffer_draws_through_renderer_background) {
#if !defined(__APPLE__)
    std::printf("    skipped: Metal zero-copy camera background is Apple-only\n");
    return;
#else
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ar-metal-bg-test", true, "Metal AR zero-copy background");
    if (!dev || dev->capabilities().backend != jage::rhi::Backend::Metal) return;
    JAGE_CHECK(dev->supports_external_images());
    if (!dev->supports_external_images()) return;

    constexpr std::uint32_t kW = 64, kH = 32;
    CFDictionaryRef empty = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[1] = {kCVPixelBufferIOSurfacePropertiesKey};
    const void* vals[1] = {empty};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef pb = nullptr;
    const CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, kW, kH, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, attrs, &pb);
    CFRelease(attrs);
    CFRelease(empty);
    JAGE_CHECK(rc == kCVReturnSuccess && pb != nullptr);
    if (pb == nullptr) return;
    // solid green (0, 255, 0) full-range BT.601: Y=150, Cb=44, Cr=21
    JAGE_CHECK(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
    auto* y_base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const std::size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    auto* uv_base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const std::size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (std::uint32_t row = 0; row < kH; ++row) std::memset(y_base + row * y_stride, 150, kW);
    for (std::uint32_t row = 0; row < kH / 2; ++row) {
        std::uint8_t* uvr = uv_base + row * uv_stride;
        for (std::uint32_t col = 0; col < kW / 2; ++col) { uvr[col * 2] = 44; uvr[col * 2 + 1] = 21; }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    static CVPixelBufferRef s_pb = nullptr;
    s_pb = pb;
    struct BackgroundSourceGuard {
        rn::CameraBackgroundSource prev;
        ~BackgroundSourceGuard() { (void)rn::register_camera_background_source(prev); }
    } source_guard{rn::register_camera_background_source([](jage::ecs::World&, jage::ecs::Entity, rn::CameraBackground& out) -> bool {
        if (s_pb == nullptr) return false;
        out.platform_image = s_pb;
        out.width = kW;
        out.height = kH;
        out.image = 1;
        out.epoch = 1;
        out.uv = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
        return true;
    })};

    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->msaa = 1;
    rn::RenderSettings s;
    s.width = kW;
    s.height = kH;
    std::vector<std::uint8_t> image;
    JAGE_CHECK(renderer.render_to_image(w, s, image, error));
    JAGE_CHECK(renderer.background_stats().uploaded == 0 && renderer.background_stats().converted == 1);
    JAGE_CHECK(dev->external_image_stats().converted > 0 && dev->external_image_stats().conversions == 1);
    // center pixel must be strongly green-dominant (G >> R and G >> B after forward + tone mapping)
    const std::size_t idx = (std::size_t{kH / 2} * kW + kW / 2) * 4;
    JAGE_CHECK(image.size() >= idx + 4 && image[idx + 1] > 180 && image[idx + 0] < 40 && image[idx + 2] < 40);

    s_pb = nullptr;
    JAGE_CHECK(renderer.render_to_image(w, s, image, error));
    dev->wait_idle();
    const jage::rhi::ExternalImageStats st = dev->external_image_stats();
    JAGE_CHECK(st.held == 0 && st.imported == st.released && dev->gpu_errors() == 0);
    CVPixelBufferRelease(pb);
#endif
}
