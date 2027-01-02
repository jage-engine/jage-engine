#include "jage/renderer/texture_draw_scene.hpp"
#include "jage/renderer/skin_scene.hpp"
// Cameras rendering into textures, camera math, runtime meshes, material overrides, readback and PNG encode.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/assets/model.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/reference.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/rhi.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/renderer.hpp"

#include "../src/render_texture_faults.hpp"
#include "../src/shader_internal.hpp"
#include "../src/shape_palette.hpp"
#include "probe_reader.hpp"

#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#endif
#if defined(_WIN32)
#include "../../rhi/src/d3d12/d3d12_faults.hpp"
#endif
#if defined(JAGE_RHI_VULKAN)
#include "../../rhi/src/vulkan/vulkan_faults.hpp"

#endif
#if defined(JAGE_RHI_GLES)
#include "../../rhi/src/gles/gles_faults.hpp"
#endif

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace rn = jage::renderer;
namespace p = jage::platform;
namespace sc = jage::schema;

namespace {
// The D3D12 debug layer's and the Vulkan validation layer's messages while it lives; every diagnostic goes on to the sink before it.
struct LayerMessages {
    std::atomic<std::uint64_t> count{0};
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    LayerMessages() noexcept {
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&sink, this);
    }
    ~LayerMessages() { jage::core::set_diagnostic_sink(previous, previous_user); }
    LayerMessages(const LayerMessages&) = delete;
    LayerMessages& operator=(const LayerMessages&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<LayerMessages*>(user);
        if (d.subsystem == "rhi" && (d.message.starts_with("d3d12 debug layer:") || d.message.starts_with("vulkan validation:"))) self->count.fetch_add(1, std::memory_order_relaxed);
        if (self->previous != nullptr) self->previous(d, self->previous_user);
    }
};
// Bytes beyond four levels against engine/renderer/tests/ref/runtime-<name>[.d3d12].rgba; `jage render runtime --write-ref` and JAGE_WRITE_REFERENCES write them.
std::size_t against_reference(const std::string& name, jage::rhi::Backend backend, const std::vector<std::uint8_t>& pixels) {
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/runtime-" + name + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    if (pixels.empty()) return 1;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(file, pixels, ref, jage::renderer::owns_reference(backend));
    if (!loaded) return loaded.outcome == jage::test::ReferenceOutcome::Missing ? SIZE_MAX : 0;
    const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 4);
    if (diff != 0) { std::printf("    %s: %zu bytes differ from the reference\n", name.c_str(), diff); jage::test::keep_actual(file, pixels); }
    return diff;
}
const std::uint8_t* pixel(const std::vector<std::uint8_t>& px, std::uint32_t width, std::uint32_t x, std::uint32_t y) { return px.data() + (static_cast<std::size_t>(y) * width + x) * 4; }
bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }
float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? (mant ? 0.0f : 1e30f) : std::ldexp(static_cast<float>(mant | 1024), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}
jage::ecs::Entity spawn(jage::ecs::World& world, const sc::Vec3& pos, const sc::Quat& rot, jage::ecs::TypeId extra) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), extra};
    const jage::ecs::Entity e = world.create(types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
    t->position = pos; t->rotation = rot;
    return e;
}
// A project whose main scene holds a screen camera "MainCam" and a camera "Minimap" rendering into a 32x16 render texture asset.
bool make_camera_project(const std::string& dir, std::string& error) {
    if (!jage::scene::Project::create(dir, "RuntimeCli", error)) return false;
    jage::scene::Project project;
    if (!project.open(dir, error)) return false;
    if (!p::create_directories(p::join(dir, "assets/textures")) || !p::write_text(p::join(dir, "assets/textures/minimap.rendertexture.json"), R"({ "jage-render-texture": 1, "width": 32, "height": 16 })")) { error = "cannot write the render texture asset"; return false; }
    jage::assets::Database db(dir);
    if (!db.open()) { error = "asset database"; return false; }
    db.scan();
    const auto rec = db.find_path("textures/minimap.rendertexture.json");
    if (rec == nullptr || !db.save()) { error = "the render texture asset has no record"; return false; }
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    if (!doc.load(scene_dir(project, "main"), issues)) { error = "main scene"; return false; }
    jage::core::json::Value main_cam, minimap;
    jage::core::json::ParseError perr;
    if (!jage::core::json::parse(R"({ "main": true, "priority": 1 })", main_cam, perr) || !jage::core::json::parse(std::string(R"({ "clear_flags": "SolidColor", "target_texture": ")") + hex + "\" }", minimap, perr)) { error = "json"; return false; }
    doc.create("MainCam", {}).components["Camera"] = main_cam;
    doc.create("Minimap", {}).components["Camera"] = minimap;
    if (!doc.save(scene_dir(project, "main"), issues)) { error = "cannot save the scene"; return false; }
    return true;
}
}  // namespace

JAGE_TEST(runtime, a_camera_renders_into_a_texture_a_second_camera_samples) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    JAGE_CHECK(renderer.stats().cameras == 2 && renderer.camera().entity == cs.main_camera.id());
    // the frame's own renders, for Unity's endCameraRendering: the target camera, then the frame camera, handed over once
    JAGE_CHECK((renderer.take_rendered_cameras() == std::vector<std::uint64_t>{cs.target_camera.id(), cs.main_camera.id()}));
    JAGE_CHECK(renderer.take_rendered_cameras().empty());
    // the target: the clear colour in the corner, the lit orange cube in the middle
    jage::assets::Image target;
    JAGE_CHECK(renderer.read_render_texture(cs.render_texture, target) && target.width == 64 && target.height == 64);
    const auto* f = reinterpret_cast<const float*>(target.pixels.data());
    JAGE_CHECK(near(f[0], 0.05f, 0.01f) && near(f[1], 0.15f, 0.01f) && near(f[2], 0.4f, 0.01f));
    const float* mid = f + (32 * 64 + 32) * 4;
    JAGE_CHECK(mid[0] > mid[2] && mid[0] > 0.1f);
    // the frame shows the texture on the quad, not the main camera's grey
    const std::uint8_t* c = pixel(frame, settings.width, settings.width / 2, settings.height / 2);
    JAGE_CHECK(std::abs(static_cast<int>(c[0]) - 124) + std::abs(static_cast<int>(c[2]) - 124) > 40);
    JAGE_CHECK(against_reference("render-texture", dev->capabilities().backend, frame) == 0);
    // split screen: the main camera on the left half, a lower screen camera on the right half
    world.get<rn::Camera>(cs.main_camera)->viewport = {0, 0, 0.5f, 1};
    const jage::ecs::Entity right = spawn(world, {0, 0, 10}, {}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* rc = world.get<rn::Camera>(right);
    rc->viewport = {0.5f, 0, 0.5f, 1}; rc->priority = -1; rc->layers = 0; rc->clear_flags = rn::CameraClearFlags::SolidColor; rc->clear_color = {0, 1, 0, 1};
    world.advance_tick();
    std::vector<std::uint8_t> split;
    JAGE_CHECK(renderer.render_to_image(world, settings, split, error));
    JAGE_CHECK(renderer.stats().cameras == 3);
    const std::uint8_t* g = pixel(split, settings.width, settings.width * 3 / 4, settings.height / 2);
    JAGE_CHECK(g[0] < 4 && g[1] > 250 && g[2] < 4);
    const std::uint8_t* l = pixel(split, settings.width, settings.width / 4, settings.height / 2);
    JAGE_CHECK(!(l[0] < 4 && l[1] > 250 && l[2] < 4));
    // Camera.Render: one camera on request, the frame camera untouched
    world.get<rn::Camera>(cs.target_camera)->clear_color = {1, 0, 0, 1};
    world.advance_tick();
    dev->begin_frame();  // the caller owns the device frame
    settings.upscaler = rn::UpscalerBackend::Fsr;
    settings.upscaler_mode = rn::UpscalerMode::Performance;
    JAGE_CHECK(renderer.render_camera(world, cs.target_camera, settings));
    JAGE_CHECK(renderer.texture_lod_bias() == 0.0f);
    settings.upscaler = rn::UpscalerBackend::None;
    dev->end_frame();
    (void)renderer.take_rendered_cameras();  // the frames before; a render on request is the caller's own
    world.advance_tick();
    dev->begin_frame();
    JAGE_CHECK(renderer.render_camera(world, cs.target_camera, settings) && renderer.take_rendered_cameras().empty());
    dev->end_frame();
    JAGE_CHECK(renderer.read_render_texture(cs.render_texture, target) && near(reinterpret_cast<const float*>(target.pixels.data())[0], 1.0f, 0.01f));
    // with every camera rendering into a texture the screen stays black, not the default view: the frame and the split-screen cameras gone
    world.destroy(cs.main_camera);
    world.destroy(right);
    world.get<rn::Camera>(cs.target_camera)->clear_color = {0.1f, 0.2f, 0.9f, 1};  // a clear colour no earlier frame wrote, so the texture shows what this frame rendered
    world.advance_tick();
    std::vector<std::uint8_t> black;
    JAGE_CHECK(renderer.render_to_image(world, settings, black, error));
    JAGE_CHECK(renderer.stats().cameras == 1);  // the target camera alone; the default view no longer draws the scene again
    const std::uint8_t* bc = pixel(black, settings.width, settings.width / 2, settings.height / 2);
    JAGE_CHECK(bc[0] == 0 && bc[1] == 0 && bc[2] == 0);
    JAGE_CHECK(renderer.read_render_texture(cs.render_texture, target));
    const float* tcorner = reinterpret_cast<const float*>(target.pixels.data());
    JAGE_CHECK(near(tcorner[0], 0.1f, 0.01f) && near(tcorner[1], 0.2f, 0.01f) && near(tcorner[2], 0.9f, 0.01f));  // the target camera rendered this frame
    const float* tmid = tcorner + (32 * 64 + 32) * 4;
    JAGE_CHECK(tmid[0] > tmid[2] && tmid[0] > 0.1f);  // against a blue clear colour, red in the middle is the cube drawn in this frame
    jage::jobs::stop();
}

// Bug: a frame without HDR was copied byte by byte into the camera's half-float texture: noise, and a lost device on D3D12.
JAGE_TEST(runtime, a_camera_fills_its_texture_with_the_same_picture_when_the_scene_has_no_hdr) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-no-hdr", true);
    if (!jage::test::require_graphics_device(dev, "runtime camera texture without HDR")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.post = false;
    settings.display_transform = rn::TonemappingMode::None;
    const auto target = [&](bool hdr, jage::assets::Image& out) {
        settings.scene_hdr = hdr;
        std::vector<std::uint8_t> frame;
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && renderer.stats().cameras == 2 && dev->lost_reason().empty());
        JAGE_CHECK(renderer.read_render_texture(cs.render_texture, out) && out.width == 64 && out.height == 64);
    };
    // the camera over the whole texture, then over its right half beside what stands there
    for (const float left : {0.0f, 0.5f}) {
        world.get<rn::Camera>(cs.target_camera)->viewport = {left, 0, 1 - left, 1};
        world.advance_tick();
        jage::assets::Image with, without;
        target(true, with);
        target(false, without);
        if (with.pixels.size() != 64u * 64u * 16u || without.pixels.size() != with.pixels.size()) { JAGE_CHECK(false); break; }
        const auto* a = reinterpret_cast<const float*>(with.pixels.data());
        const auto* b = reinterpret_cast<const float*>(without.pixels.data());
        double sum = 0;
        float most = 0;
        for (std::size_t i = 0; i < 64u * 64u * 4u; ++i) {
            const float off = std::fabs(std::clamp(a[i], 0.0f, 1.0f) - b[i]);
            most = std::max(most, std::isfinite(off) ? off : 1.0f);
            sum += static_cast<double>(std::isfinite(off) ? off : 1.0f);
        }
        const float* corner = b + 4 * 63;
        const float* cube = b + (32 * 64 + (left == 0 ? 32 : 48)) * 4;
        std::printf("    the camera from %.1f: %.5f apart on average, %.5f at most, the corner %.3f %.3f %.3f\n", static_cast<double>(left), sum / (64 * 64 * 4), static_cast<double>(most),
                    static_cast<double>(corner[0]), static_cast<double>(corner[1]), static_cast<double>(corner[2]));
        JAGE_CHECK(sum / (64 * 64 * 4) < 0.01 && near(corner[0], 0.05f, 0.01f) && near(corner[1], 0.15f, 0.01f) && near(corner[2], 0.4f, 0.01f));
        JAGE_CHECK(cube[0] > cube[2] && cube[0] > 0.1f);
    }
    // Bug: a frame drawn below its display size spread the camera's picture over that size, and the texture kept a corner of it.
    world.get<rn::Camera>(cs.target_camera)->viewport = {0, 0, 1, 1};
    world.advance_tick();
    jage::assets::Image plain, below;
    target(false, plain);
    settings.display_width = settings.width * 2;
    settings.display_height = settings.height * 2;
    target(false, below);
    double off = 1;
    if (below.pixels.size() == plain.pixels.size() && !plain.pixels.empty()) {
        const auto* a = reinterpret_cast<const float*>(plain.pixels.data());
        const auto* b = reinterpret_cast<const float*>(below.pixels.data());
        off = 0;
        for (std::size_t i = 0; i < 64u * 64u * 4u; ++i) off += static_cast<double>(std::fabs(a[i] - b[i])) / (64 * 64 * 4);
    }
    std::printf("    a frame below its display size: %.5f apart on average\n", off);
    JAGE_CHECK(off < 0.002);
    jage::jobs::stop();
}

JAGE_TEST(runtime, eight_viewport_cameras_time_each_camera_without_query_pool_warnings) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-8cam", false);
    if (!jage::test::require_graphics_device(dev, "runtime 8-camera")) return;
    if (!jage::jobs::started()) jage::jobs::start();

    struct DiagCap {
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<DiagCap*>(u);
            if (d.severity >= jage::core::Severity::Warning && std::string_view(d.subsystem) == "rhi")
                c->warnings.emplace_back(d.message);
            if (c->prev != nullptr) c->prev(d, c->prev_user);
        }
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink(&DiagCap::sink, &cap);

    {
        const jage::core::ProfilerConsumer consumer;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::CameraTargetScene cs;
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
        world.destroy(cs.target_camera);

        // Eight tiled viewport cameras: 7 lower cameras on their own camera_graphs_ plus the main camera on graph.
        constexpr int kCams = 8;
        const float strip = 1.0f / static_cast<float>(kCams);
        world.get<rn::Camera>(cs.main_camera)->viewport = {0.0f, 0.0f, strip, 1.0f};
        world.get<rn::Camera>(cs.main_camera)->priority = kCams - 1;
        for (int i = 1; i < kCams; ++i) {
            const jage::ecs::Entity cam = spawn(world, {0, 1.5f, 3.2f}, {}, jage::ecs::type_id<rn::Camera>());
            rn::Camera* c = world.get<rn::Camera>(cam);
            c->viewport = {strip * static_cast<float>(i), 0.0f, strip, 1.0f};
            c->priority = i - 1;
            c->layers = 1;
            c->clear_flags = rn::CameraClearFlags::SolidColor;
            c->clear_color = {0.05f * static_cast<float>(i), 0.1f, 0.2f, 1.0f};
        }
        world.advance_tick();

        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = 512;
        settings.height = 128;
        jage::rhi::TextureDesc td;
        td.width = settings.width;
        td.height = settings.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        const jage::rhi::TextureHandle target = dev->create_texture(td);
        jage::rendergraph::Graph graph(*dev);

        // Add a directional sun and step pass counts across frames 0, 1, 2 so all 8 camera graphs grow timestamp pools while prior frames are in flight.
        const jage::ecs::Entity sun = spawn(world, {0, 10, 0}, rn::quat_from_euler_degrees(-45, 30, 0), jage::ecs::type_id<rn::Light>());
        if (auto* l = world.get<rn::Light>(sun)) { l->kind = rn::LightKind::Directional; l->shadows = true; l->intensity = 2.0f; }
        world.advance_tick();
        std::size_t resolved_cameras = 0, nonzero_cameras = 0;
        const int total_frames = static_cast<int>(std::max(1u, dev->frames_in_flight())) + 6;
        for (int f = 0; f < total_frames; ++f) {
            rn::RenderSettings fs = settings;
            fs.shadows = f >= 1;
            fs.post = f >= 2;
            fs.ambient_occlusion = f >= 2 ? rn::AmbientOcclusionForm::Full : rn::AmbientOcclusionForm::Off;
            fs.contact_shadows = f >= 2 ? rn::ContactShadowsTier::High : rn::ContactShadowsTier::Off;
            if (f == total_frames - 1) jage::core::reset();
            dev->begin_frame();
            graph.begin();
            const jage::rendergraph::TextureId id = graph.import_texture(target, f == 0 ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
            renderer.render(world, graph, id, fs);
            graph.export_resource(id, jage::rhi::ResourceState::CopySource);
            JAGE_CHECK(graph.compile());
            graph.execute();
            dev->end_frame();
            if (f == total_frames - 1) {
                const jage::core::Capture snap = jage::core::capture();
                for (const jage::core::CounterSample& csamp : snap.counters) {
                    if (std::string_view(csamp.name) == "gpu-frame-ns") {
                        ++resolved_cameras;
                        if (csamp.value > 0) ++nonzero_cameras;
                    }
                }
            }
        }
        JAGE_CHECK(renderer.stats().cameras == kCams);
        dev->wait_idle();
        dev->destroy(target);
        std::printf("    8-cam: frames_in_flight=%u cameras=%u resolved=%zu nonzero=%zu rhi_warnings=%zu\n",
                    dev->frames_in_flight(), renderer.stats().cameras, resolved_cameras, nonzero_cameras, cap.warnings.size());
        if (dev->capabilities().timestamps && dev->capabilities().backend != jage::rhi::Backend::Gles) {
            JAGE_CHECK(resolved_cameras == kCams);
            if (dev->capabilities().backend == jage::rhi::Backend::Metal) JAGE_CHECK(nonzero_cameras == kCams);
        }
    }

    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    JAGE_CHECK(cap.warnings.empty());
    jage::jobs::stop();
}

JAGE_TEST(runtime, camera_math_round_trips_through_screen_viewport_and_world) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const jage::ecs::Entity cam = spawn(world, {1, 2, 3}, rn::quat_from_euler_degrees(-20, 35, 0), jage::ecs::type_id<rn::Camera>());
    const rn::Mat4 w = rn::Extractor::world_matrix(world, cam);
    const sc::Vec3 points[] = {{0.4f, 1.1f, -4}, {-2, 0, -1}, {3, 5, -8}};
    for (const bool ortho : {false, true}) {
        for (const sc::Vec4 rect : {sc::Vec4{0, 0, 1, 1}, sc::Vec4{0.25f, 0.5f, 0.5f, 0.5f}}) {
            rn::Camera c = *world.get_read<rn::Camera>(cam);
            c.orthographic = ortho; c.ortho_size = 3; c.viewport = rect;
            // an AR lens's principal point offset in the perspective case, which the orthographic case ignores
            c.lens_offset = {0.03f, -0.02f};
            const float aspect = rn::camera_aspect(c, 640, 360);
            for (const sc::Vec3& pt : points) {
                // world to viewport against the renderer's own projection
                const sc::Vec3 v = rn::world_to_viewport_point(c, w, aspect, pt);
                const sc::Vec4 clip = (rn::camera_projection(c, aspect) * rn::camera_view(w)).transform({pt.x, pt.y, pt.z, 1});
                JAGE_CHECK(near(v.x, (clip.x / clip.w + 1) / 2, 1e-4f) && near(v.y, (1 - clip.y / clip.w) / 2, 1e-4f));
                const sc::Vec3 back = rn::viewport_to_world_point(c, w, aspect, v);
                JAGE_CHECK(near(back.x, pt.x, 1e-3f) && near(back.y, pt.y, 1e-3f) && near(back.z, pt.z, 1e-3f));
                const sc::Vec3 s = rn::world_to_screen_point(c, w, 640, 360, pt);
                const sc::Vec3 sv = rn::screen_to_viewport_point(c, 640, 360, s);
                JAGE_CHECK(near(sv.x, v.x, 1e-4f) && near(sv.y, v.y, 1e-4f) && near(sv.z, v.z, 1e-4f));
                const sc::Vec3 sw = rn::screen_to_world_point(c, w, 640, 360, s);
                JAGE_CHECK(near(sw.x, pt.x, 1e-3f) && near(sw.y, pt.y, 1e-3f) && near(sw.z, pt.z, 1e-3f));
                // the ray through the point's pixel passes through the point, starting on the near plane
                const rn::Ray r = rn::screen_point_to_ray(c, w, 640, 360, {s.x, s.y});
                const sc::Vec3 d{pt.x - r.origin.x, pt.y - r.origin.y, pt.z - r.origin.z};
                JAGE_CHECK(rn::length(rn::cross(d, r.direction)) < 1e-3f * rn::length(d) && rn::dot(d, r.direction) > 0);
                JAGE_CHECK(near(rn::world_to_viewport_point(c, w, aspect, r.origin).z, c.near_plane, 1e-3f));
            }
        }
    }
    // the lens offset moves the projection's centre: the view axis lands at the offset in clip space
    rn::Camera shifted = *world.get_read<rn::Camera>(cam);
    shifted.lens_offset = {0.03f, -0.02f};
    const sc::Vec3 axis = w.transform_point({0, 0, -5});
    const sc::Vec3 at = rn::world_to_viewport_point(shifted, w, 16.0f / 9.0f, axis);
    JAGE_CHECK(near(at.x, (1 - 0.03f) / 2, 1e-5f) && near(at.y, (1 - 0.02f) / 2, 1e-5f));
    // an aspect set by a script replaces the pixel rect's in the projection (Unity's Camera.aspect)
    rn::Camera wide = *world.get_read<rn::Camera>(cam);
    wide.aspect = 2.5f;
    JAGE_CHECK(rn::camera_aspect(wide, 640, 360) == 2.5f && near(rn::world_to_viewport_point(wide, w, 2.5f, {1, 0, -5}).x, (rn::camera_projection(wide, 2.5f) * rn::camera_view(w)).transform({1, 0, -5, 1}).x / (rn::camera_projection(wide, 2.5f) * rn::camera_view(w)).transform({1, 0, -5, 1}).w * 0.5f + 0.5f, 1e-4f));
    // the screen centre of a camera looking down -z at the origin
    const jage::ecs::Entity straight = spawn(world, {0, 0, 0}, {}, jage::ecs::type_id<rn::Camera>());
    const rn::Ray centre = rn::screen_point_to_ray(*world.get_read<rn::Camera>(straight), rn::Extractor::world_matrix(world, straight), 1280, 720, {640, 360});
    JAGE_CHECK(near(centre.direction.z, -1, 1e-5f) && near(centre.origin.z, -0.1f, 1e-5f));
    // main camera: the main flag with the highest priority; render order: targets, then screens, by priority
    JAGE_CHECK(!rn::main_camera(world).valid());
    world.get<rn::Camera>(cam)->main = true;
    world.get<rn::Camera>(straight)->main = true;
    world.get<rn::Camera>(straight)->priority = 2;
    JAGE_CHECK(rn::main_camera(world) == straight);
    world.get<rn::Camera>(cam)->target_texture.id = 99;
    world.get<rn::Camera>(cam)->priority = 10;
    const std::vector<rn::CameraEntry> order = rn::cameras_in_render_order(world);
    JAGE_CHECK(order.size() == 2 && order[0].entity == cam && order[1].entity == straight);
    // the CLI twin over a project scene
    const jage::test::TempDir dir_tmp_1("runtime-camera-cli", false);
    const std::string& dir = dir_tmp_1.path();
    std::string error;
    JAGE_CHECK(make_camera_project(dir, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    p::ProcessResult res;
    const std::string_view list[] = {"camera", dir, "main", "list"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, list, res) && res.stdout_text.find("Minimap: priority 0, target 32x16") != std::string::npos && res.stdout_text.find("MainCam: priority 1, screen, viewport 0 0 1 1, main, renders the frame") != std::string::npos);
    const std::string_view ray[] = {"camera", dir, "main", "ray", "--camera", "MainCam", "--point", "640,360"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ray, res) && res.stdout_text.find("direction 0.000000 0.000000 -1.000000") != std::string::npos);
    const std::string_view project[] = {"camera", dir, "main", "project", "--camera", "Minimap", "--world", "0,0,-10"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, project, res) && res.stdout_text.find("viewport 0.500000 0.500000 10.000000 screen 16.000 8.000") != std::string::npos);
    const std::string_view missing[] = {"camera", dir, "main", "ray", "--camera", "Nobody", "--point", "1,1"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, missing, res, 1) && res.stdout_text.find("no camera named Nobody") != std::string::npos);
    // the effects of one camera, written into the scene
    const std::string_view off[] = {"camera", dir, "main", "effects", "--camera", "Minimap", "--off", "clouds,particles"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, off, res) && res.stdout_text.find("Minimap: without clouds, particles") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, list, res) && res.stdout_text.find("viewport 0 0 1 1, without clouds, particles\n") != std::string::npos && res.stdout_text.find("renders the frame\n") != std::string::npos);
    const std::string_view shadows_only[] = {"camera", dir, "main", "effects", "--camera", "Minimap", "--off", "all", "--on", "shadows"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, shadows_only, res) && res.stdout_text.find("Minimap: without ambient_occlusion, contact_shadows, decals, clouds, fog, particles, precipitation") != std::string::npos);
    const std::string_view wrong[] = {"camera", dir, "main", "effects", "--camera", "Minimap", "--off", "cloud"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, wrong, res, 2) && res.stdout_text.find("no effect named cloud") != std::string::npos);
    const std::string_view on[] = {"camera", dir, "main", "effects", "--camera", "Minimap", "--on", "all"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, on, res) && res.stdout_text.find("Minimap: every effect") != std::string::npos);
    (void)p::remove_directory(dir);
}

// Bug: destroy_material left the material's store record behind, so every create after a destroy grew the store by one record.
JAGE_TEST(runtime, a_destroyed_material_gives_its_store_record_back) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-destroy-material", true);
    if (!jage::test::require_graphics_device(dev, "runtime material records")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const auto key = [](std::uint64_t id) { char k[48]; std::snprintf(k, sizeof k, "runtime-material:%016llx", static_cast<unsigned long long>(id)); return std::string(k); };
    const std::uint64_t first = renderer.create_material("destroyed", rn::RuntimeMaterial("Lit"));
    renderer.sync_runtime_assets();
    const std::uint32_t index = renderer.materials().find(key(first));
    const std::size_t live = renderer.materials().live_count(), records = renderer.materials().count();
    JAGE_CHECK(index != 0xFFFFFFFFu && renderer.bound_material(first) == index);
    JAGE_CHECK(renderer.destroy_material(first));
    std::printf("    after destroy: record %u, live %zu of %zu before\n", renderer.materials().find(key(first)), renderer.materials().live_count(), live);
    JAGE_CHECK(renderer.materials().find(key(first)) == 0xFFFFFFFFu && renderer.materials().live_count() + 1 == live);
    const std::uint64_t second = renderer.create_material("after", rn::RuntimeMaterial("Lit"));
    renderer.sync_runtime_assets();
    // the slot comes back under a new handle (manual 15, "Material handles")
    const std::uint32_t again = renderer.materials().find(key(second));
    JAGE_CHECK(rn::MaterialStore::gpu_index(again) == rn::MaterialStore::gpu_index(index) && again != index && renderer.materials().count() == records && renderer.materials().live_count() == live);
    JAGE_CHECK(renderer.destroy_material(second));
}

JAGE_TEST(runtime, a_dynamic_mesh_draws_like_an_asset_mesh_and_updates_in_place) {
    // index formats: 16-bit meshes stop at 65535 vertices
    {
        rn::DynamicMesh big;
        const std::vector<sc::Vec3> many(70000);
        JAGE_CHECK(!big.set_positions(many) && big.vertex_count() == 0);
        JAGE_CHECK(big.set_index_format(rn::IndexFormat::UInt32) && big.set_positions(many) && !big.set_index_format(rn::IndexFormat::UInt16));
        const std::uint32_t far[] = {0, 1, 69999};
        JAGE_CHECK(big.set_indices(far) && big.index_count() == 3);
        const sc::Vec3 three[3] = {};
        JAGE_CHECK(big.set_positions(three) && big.index_count() == 0 && !big.set_normals(std::vector<sc::Vec3>(4)));
    }
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer render steps")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::DynamicMeshScene ds;
    JAGE_CHECK(rn::build_dynamic_mesh_scene(renderer, world, ds, error));
    rn::DynamicMesh& mesh = *renderer.dynamic_mesh(ds.mesh);
    JAGE_CHECK(mesh.index_format() == rn::IndexFormat::UInt16 && near(mesh.bounds_min().x, -2, 1e-6f) && near(mesh.bounds_max().z, 2, 1e-6f) && near(mesh.normals()[0].y, 1, 1e-5f));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> flat, hill;
    JAGE_CHECK(renderer.render_to_image(world, settings, flat, error));
    JAGE_CHECK(renderer.stats().visible == 2 && renderer.stats().buckets == 2);
    const std::size_t store = renderer.meshes().count();
    const rn::GpuMesh& last = *renderer.meshes().mesh(renderer.bound_mesh(rn::Renderer::submesh_id(ds.mesh, 1)));
    const jage::rhi::BufferHandle indices = last.lods[0].indices;
    JAGE_CHECK(against_reference("dynamic-mesh", dev->capabilities().backend, flat) == 0);
    // raised into a hill: a vertex-only change keeps the store entries and their index buffers
    JAGE_CHECK(rn::shape_dynamic_mesh_scene(renderer, ds, 1.2f));
    JAGE_CHECK(renderer.render_to_image(world, settings, hill, error));
    JAGE_CHECK(renderer.meshes().count() == store && renderer.stats().visible == 2 && near(last.bounds_max.y, 1.2f, 0.05f) && last.lods[0].indices == indices);
    JAGE_CHECK(jage::rhi::compare_reference(flat, hill, 4) > 1000);
    JAGE_CHECK(against_reference("dynamic-mesh-updated", dev->capabilities().backend, hill) == 0);
    // an emptied submesh stops drawing; destroying the mesh unbinds both
    JAGE_CHECK(mesh.set_indices({}, 1));
    JAGE_CHECK(renderer.render_to_image(world, settings, hill, error) && renderer.stats().visible == 1);
    JAGE_CHECK(renderer.destroy_mesh(ds.mesh) && renderer.render_to_image(world, settings, hill, error) && renderer.stats().visible == 0);
    jage::jobs::stop();
}

// The submeshes probe's scene: each primitive in its own material, an empty entry draws nothing.
// Bug: RenderStats::visible and the LOD histogram counted a renderer once per submesh it drew, not once.
JAGE_TEST(runtime, a_two_primitive_mesh_draws_its_parts_and_counts_as_one_renderer) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SubmeshScene ss;
    JAGE_CHECK(rn::build_submesh_scene(renderer, world, ss, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    std::string why;
    JAGE_CHECK(rn::submesh_scene_matches(world, ss, frame, settings.width, settings.height, why));
    if (!why.empty()) std::printf("    %s\n", why.c_str());
    const rn::RenderStats& st = renderer.stats();
    std::uint32_t histogram = 0;
    for (const std::uint32_t n : st.lod_histogram) histogram += n;
    JAGE_CHECK(st.instances == 3 && st.visible == 2 && histogram == 2 && renderer.mesh_part_count(ss.mesh) == 2);
    jage::jobs::stop();
}

// A renderer whose slot 0 holds no material (an import whose material lies outside the project) draws with the default material.
JAGE_TEST(runtime, a_renderer_without_a_material_draws_with_the_default_material_and_warns_once_per_mesh) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::MaterialOverrideScene ms;
    JAGE_CHECK(rn::build_material_override_scene(renderer, world, ms, error));
    for (const jage::ecs::Entity c : ms.cubes) {
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(c);
        mr->material.id = 0;
        if (world.get<rn::MaterialOverride>(c) != nullptr) world.get<rn::MaterialOverride>(c)->block = 0;
    }
    // the cubes have no name of their own: the warning takes the one of the object they belong to
    const jage::ecs::Entity shelf = world.create<jage::scene::Transform, jage::scene::EntityName>();
    world.get<jage::scene::EntityName>(shelf)->name = jage::schema::intern("Shelf");
    for (const jage::ecs::Entity c : ms.cubes) JAGE_CHECK(jage::ecs::set_parent(world, c, shelf));
    world.advance_tick();
    struct Seen { std::vector<std::string> messages; } seen;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer") static_cast<Seen*>(user)->messages.emplace_back(d.message);
    }, &seen);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> pixels, again;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error));
    jage::core::set_diagnostic_sink(previous, previous_user);
    // every cube draws in one bucket of the default material, the frame shows them, and one warning names the mesh
    std::uint32_t drawn = 0;
    for (const rn::Bucket& b : renderer.buckets()) if (b.mesh == ms.mesh_cube) { JAGE_CHECK(b.material == renderer.materials().default_material()); drawn += b.instance_count; }
    JAGE_CHECK(drawn == ms.cubes.size() && renderer.stats().visible >= ms.cubes.size());
    std::size_t warnings = 0;
    for (const std::string& m : seen.messages) if (m.find("has no material: it draws with the default material") != std::string::npos) {
        ++warnings;
        std::printf("    %s\n", m.c_str());
        JAGE_CHECK(m.starts_with("Shelf (entity " + std::to_string(shelf.id()) + ")"));
    }
    JAGE_CHECK(warnings == 1);
    // the cubes are in the frame: without their mesh the frame differs
    for (const jage::ecs::Entity c : ms.cubes) world.get<rn::MeshRenderer>(c)->mesh.id = 0;
    world.advance_tick();
    std::vector<std::uint8_t> bare;
    JAGE_CHECK(renderer.render_to_image(world, settings, bare, error));
    JAGE_CHECK(jage::rhi::compare_reference(pixels, bare, 4) > 1000);
    jage::jobs::stop();
}

// Acceptance: a skinned renderer skins every submesh with the entity's one pose: both parts move with the bone.
JAGE_TEST(runtime, a_skinned_two_primitive_mesh_moves_both_parts_with_its_pose) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SubmeshScene ss;
    JAGE_CHECK(rn::build_submesh_scene(renderer, world, ss, error));
    // the animator limits a child mesh to the first of two opposing joints
    for (std::uint32_t p = 0; p < 2; ++p) {
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel l;
        l.mesh = ss.primitives[p];
        l.mesh.joints.assign(l.mesh.positions.size() * 4, 0);
        l.mesh.weights.assign(l.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < l.mesh.positions.size(); ++v) {
            l.mesh.weights[v * 4] = 0.5f;
            l.mesh.joints[v * 4 + 1] = 1;
            l.mesh.weights[v * 4 + 1] = 0.5f;
        }
        blob.lods.push_back(std::move(l));
        const jage::assets::Mat4 inverse_bind[2] = {};
        JAGE_CHECK(renderer.bind_skin(rn::mesh_part_key(ss.mesh, p), blob, inverse_bind));
    }
    JAGE_CHECK(world.add(ss.listed, jage::ecs::type_id<rn::SkinnedMesh>()));
    renderer.set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.size() != 2) return false;
        bones[0] = rn::Mat4::translation(0.3f, 0, 0);
        bones[1] = rn::Mat4::translation(-0.3f, 0, 0);
        return true;
    });
    const auto root = world.create<jage::scene::Transform>();
    JAGE_CHECK(jage::ecs::set_parent(world, ss.listed, root));
    const std::unordered_map<std::uint64_t, std::uint32_t> limits{{root.id(), 1}};
    renderer.set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, nullptr, &limits}; });
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    const rn::Camera& cam = *world.get_read<rn::Camera>(ss.camera);
    const rn::Mat4 cw = rn::Extractor::world_matrix(world, ss.camera);
    auto at = [&](float x) {
        const sc::Vec3 v = rn::world_to_viewport_point(cam, cw, rn::camera_aspect(cam, settings.width, settings.height), {x, 0, 0});
        const std::size_t px = static_cast<std::size_t>(v.x * static_cast<float>(settings.width)), py = static_cast<std::size_t>(v.y * static_cast<float>(settings.height));
        const std::uint8_t* c = &frame[(py * settings.width + px) * 4];
        std::printf("    x %.2f: %u %u %u\n", static_cast<double>(x), c[0], c[1], c[2]);
        return std::array<std::uint8_t, 3>{c[0], c[1], c[2]};
    };
    // the listed renderer spans x -2.1 to -1.2 (red) and -1.0 to -0.2 (blue) in its bind pose
    const auto gone = at(-2.0f), red = at(-1.05f), blue = at(0.0f);
    JAGE_CHECK(gone[0] < 30 && gone[1] < 30 && gone[2] < 30);
    JAGE_CHECK(red[0] > 180 && red[2] < 60 && blue[2] > 180 && blue[0] < 60);
    JAGE_CHECK(renderer.skin_stats().instances == 2);
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_skinned_mesh_does_not_draw_in_its_bind_pose_while_skinning_builds) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SubmeshScene ss;
    JAGE_CHECK(rn::build_submesh_scene(renderer, world, ss, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> frame;
    // warm the forward material pipelines first so only skinning is cold when threading starts
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    for (std::uint32_t p = 0; p < 2; ++p) {
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel l;
        l.mesh = ss.primitives[p];
        l.mesh.joints.assign(l.mesh.positions.size() * 4, 0);
        l.mesh.weights.assign(l.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < l.mesh.positions.size(); ++v) l.mesh.weights[v * 4] = 1;
        blob.lods.push_back(std::move(l));
        const jage::assets::Mat4 inverse_bind[1] = {};
        JAGE_CHECK(renderer.bind_skin(rn::mesh_part_key(ss.mesh, p), blob, inverse_bind));
    }
    JAGE_CHECK(world.add(ss.listed, jage::ecs::type_id<rn::SkinnedMesh>()));
    renderer.set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.empty()) return false; bones[0] = rn::Mat4::translation(0.3f, 0, 0); return true; });
    world.advance_tick();
    const rn::Camera& cam = *world.get_read<rn::Camera>(ss.camera);
    const rn::Mat4 cw = rn::Extractor::world_matrix(world, ss.camera);
    auto at = [&](float x) {
        const sc::Vec3 v = rn::world_to_viewport_point(cam, cw, rn::camera_aspect(cam, settings.width, settings.height), {x, 0, 0});
        const std::size_t px = static_cast<std::size_t>(v.x * static_cast<float>(settings.width)), py = static_cast<std::size_t>(v.y * static_cast<float>(settings.height));
        const std::uint8_t* c = &frame[(py * settings.width + px) * 4];
        return std::array<std::uint8_t, 3>{c[0], c[1], c[2]};
    };
    renderer.set_threaded_pipelines(true, 0, 0);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    bool saw_pending = false, drew_bind_pose = false, saw_posed = false;
    std::size_t on_frame = 0;
    for (const jage::test::HangDeadline deadline; deadline.open();) {
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
            if ((o.kind == "pipeline" || o.kind == "compute pipeline") && o.thread == self) ++on_frame;
        }
        const auto bind_edge = at(-2.0f), red_mid = at(-1.5f), posed_red = at(-1.05f), posed_blue = at(0.0f);
        if (renderer.skin_stats().dispatches == 0) {
            saw_pending = true;
            if (bind_edge[0] >= 30 || red_mid[0] >= 30) {
                drew_bind_pose = true;
                std::printf("    pending bind-pose leak: x=-2.0 (%u,%u,%u) x=-1.5 (%u,%u,%u)\n", bind_edge[0], bind_edge[1], bind_edge[2], red_mid[0], red_mid[1], red_mid[2]);
            }
            jage::platform::sleep_ns(5000000);
        } else {
            JAGE_CHECK(bind_edge[0] < 30 && bind_edge[1] < 30 && bind_edge[2] < 30);
            JAGE_CHECK(posed_red[0] > 180 && posed_red[2] < 60 && posed_blue[2] > 180 && posed_blue[0] < 60);
            saw_posed = true;
            break;
        }
    }
    jage::rhi::note_objects(false);
    renderer.set_threaded_pipelines(false);
    JAGE_CHECK(saw_pending && !drew_bind_pose && saw_posed && on_frame == 0);
    jage::jobs::stop();
}

// Uv channel 3 with four components reaches the shaders as a second vertex stream (Lit/GroundSplat's TEXCOORD3)
JAGE_TEST(runtime, a_dynamic_meshs_four_component_uv_channel_3_becomes_its_second_stream) {
    rn::DynamicMesh m;
    const sc::Vec3 tri[3] = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}};
    const sc::Vec4 weights[3] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 0.5f, 0.5f}};
    JAGE_CHECK(m.set_positions(tri) && m.set_uvs4(3, weights) && m.uvs4(3).size() == 3 && near(m.uvs(3)[1].y, 1, 0) && near(m.uvs4(3)[2].w, 0.5f, 0));
    JAGE_CHECK(!m.set_uvs4(8, weights) && !m.set_uvs4(3, std::span<const sc::Vec4>(weights, 2)));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer upload steps")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t id = renderer.create_mesh("splat");
    rn::DynamicMesh& dm = *renderer.dynamic_mesh(id);
    const std::uint32_t idx[3] = {0, 1, 2};
    JAGE_CHECK(dm.set_positions(tri) && dm.set_indices(idx) && dm.set_uvs4(3, weights));
    renderer.sync_runtime_assets();
    const rn::GpuMesh* gm = renderer.meshes().mesh(renderer.bound_mesh(id));
    JAGE_CHECK(gm != nullptr && !gm->lods.empty() && gm->lods[0].extra.valid() && gm->lods[0].extra_stride == 16 && gm->lods[0].extra_kind == rn::ExtraStreamKind::Splat);
    // two components: switches from the splat stream to the optional UV2/UV3 stream
    const sc::Vec2 flat[3] = {};
    JAGE_CHECK(dm.set_uvs(3, flat));
    renderer.sync_runtime_assets();
    JAGE_CHECK(gm->lods[0].extra.valid() && gm->lods[0].extra_stride == 16 && gm->lods[0].extra_kind == rn::ExtraStreamKind::Uv23);
    // cleared again: no second stream
    JAGE_CHECK(dm.set_uvs(3, {}));
    renderer.sync_runtime_assets();
    JAGE_CHECK(!gm->lods[0].extra.valid() && gm->lods[0].extra_stride == 0 && gm->lods[0].extra_kind == rn::ExtraStreamKind::None);
    JAGE_CHECK(renderer.destroy_mesh(id));
}

JAGE_TEST(runtime, a_dynamic_mesh_carries_a_packed_shadow_stream_of_position_normal_and_uv0) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer upload steps")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t id = renderer.create_mesh("caster");
    rn::DynamicMesh& dm = *renderer.dynamic_mesh(id);
    const sc::Vec3 tri[3] = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}};
    const std::uint32_t idx[3] = {0, 1, 2};
    JAGE_CHECK(dm.set_positions(tri) && dm.set_indices(idx));
    renderer.sync_runtime_assets();
    const rn::GpuMesh* gm = renderer.meshes().mesh(renderer.bound_mesh(id));
    JAGE_CHECK(gm != nullptr && !gm->lods.empty() && gm->lods[0].shadow.valid() && !(gm->lods[0].shadow == gm->lods[0].vertices));
    JAGE_CHECK(renderer.destroy_mesh(id));
}

// Bug: a run-time mesh whose vertices were written again in each frame had every instance of the scene compared in each frame.
JAGE_TEST(runtime, a_dynamic_mesh_rewritten_in_each_frame_compares_no_instance) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer upload steps")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t id = renderer.create_mesh("rewritten");
    rn::DynamicMesh& dm = *renderer.dynamic_mesh(id);
    sc::Vec3 tri[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const std::uint32_t idx[3] = {0, 1, 2};
    JAGE_CHECK(dm.set_positions(tri) && dm.set_indices(idx));
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 0, 5};
    const jage::ecs::Entity drawn = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(drawn)->mesh.id = id;
    jage::scene::TransformSystem{}.update(w);
    rn::RenderSettings rs;
    rs.width = 32; rs.height = 32; rs.msaa = 1; rs.post = false; rs.shadows = false;
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(renderer.render_to_image(w, rs, rgba, error) && renderer.render_to_image(w, rs, rgba, error));
    const std::uint32_t bound = renderer.bound_mesh(id);
    std::uint32_t compared = 0;
    for (int f = 1; f <= 4; ++f) {
        tri[2].y = 1.0f + 0.1f * static_cast<float>(f);
        JAGE_CHECK(dm.set_positions(tri));
        dm.recalculate_bounds();
        JAGE_CHECK(renderer.render_to_image(w, rs, rgba, error));
        compared += renderer.stats().cull_compared;
    }
    const rn::GpuMesh* gm = renderer.meshes().mesh(bound);
    std::printf("    %u instances compared over four frames that wrote the vertices again\n", compared);
    JAGE_CHECK(compared == 0 && renderer.bound_mesh(id) == bound && gm != nullptr && gm->bounds_max.y > 1.3f);
    JAGE_CHECK(renderer.destroy_mesh(id));
}

namespace {
void render_shape(bool measure) {
    auto dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "shape reference")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::MaterialOverrideScene ms;
    JAGE_CHECK(rn::build_material_override_scene(renderer, world, ms, error));
    jage::assets::MeshBlob blob;
    auto& p = blob.lods.emplace_back().mesh;
    p = rn::make_cube(0.8f);
    if (measure) {
        // Four 250-vertex dispatches, with the original indexed surface for the reference.
        auto expand = [](auto& stream) {
            const auto n = stream.size();
            if (n) for (std::size_t i = n; i < 250; ++i) stream.push_back(stream[i % n]);
        };
        expand(p.positions);
        expand(p.normals);
        expand(p.tangents);
        expand(p.uv0);
        expand(p.uv1);
        expand(p.colors);
    }
    auto& shape = p.shapes.emplace_back();
    shape.name = "Expand";
    shape.initial = 1;
    for (std::size_t i = 0; i < p.positions.size(); ++i) {
        auto& v = p.positions[i];
        v.y *= 0.5f;
        shape.deltas.push_back({static_cast<std::uint32_t>(i), {0, v.y, 0}, {}, {}});
    }
    if (!measure) p.shapes.emplace_back().name = "Rest";
    const auto mesh = world.get_read<rn::MeshRenderer>(ms.cubes.front())->mesh.id;
    renderer.bind_mesh(mesh, renderer.meshes().add_primitive("shape/base", p));
    JAGE_CHECK(renderer.bind_skin(mesh, blob, {}));
    renderer.time_skinning(measure);
    std::vector<std::uint8_t> pixels;
    const auto settings = rn::test_scene_settings();
    for (int i = 0; i < 3; ++i) JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    const auto warm = renderer.skin_stats();
    if (measure) for (int i = 0; i < 32; ++i) JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    const auto stats = renderer.skin_stats();
    JAGE_CHECK(stats.vertices == ms.cubes.size() * p.positions.size());
    if (measure) {
        JAGE_CHECK(stats.vertices == 1000);
        if (stats.timed_vertices > warm.timed_vertices) std::printf("shape pass %.1f GPU ns/1000 vertices (%llu samples, %llu vertices)\n",
            static_cast<double>(stats.timed_gpu_ns - warm.timed_gpu_ns) * 1000 / static_cast<double>(stats.timed_vertices - warm.timed_vertices),
            static_cast<unsigned long long>(stats.timed_frames - warm.timed_frames), static_cast<unsigned long long>(stats.timed_vertices - warm.timed_vertices));
        return;
    }
    JAGE_CHECK(against_reference("material-override", dev->capabilities().backend, pixels) == 0);
    const auto target = pixels;
    std::size_t calls = 0;
    renderer.set_shape_source([&](const auto&, auto, auto names, std::span<float> weights) {
        ++calls;
        JAGE_CHECK(names.size() == 2 && weights.size() == 2);
        std::ranges::fill(weights, 0.0f);
    });
    for (int i = 0; i < 2; ++i) JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    std::printf("    two-channel source calls in two frames: %zu\n", calls);
    JAGE_CHECK(calls == 2 * ms.cubes.size());
    JAGE_CHECK(renderer.skin_stats().vertices == 0 && jage::rhi::compare_reference(target, pixels, 4) > 1000);
    for (const auto& e : renderer.extracted()) if (e.renderer_mesh == mesh) JAGE_CHECK(!e.skinned);
}

}  // namespace

JAGE_TEST(runtime, a_unit_shape_reaches_the_static_target_before_lighting_and_shadows) { render_shape(false); }

JAGE_TEST(bench, a_thousand_shaped_vertices) { render_shape(true); }

JAGE_TEST(runtime, a_material_override_on_one_instance_leaves_the_others_batched) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::MaterialOverrideScene ms;
    JAGE_CHECK(rn::build_material_override_scene(renderer, world, ms, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    // the bucket of the material keeps the three unchanged cubes, the override draws in one bucket of its own
    auto cube_buckets = [&]() { std::vector<std::pair<std::uint32_t, std::uint32_t>> out; for (const rn::Bucket& b : renderer.buckets()) if (b.mesh == ms.mesh_cube) out.emplace_back(b.material, b.instance_count); std::sort(out.begin(), out.end()); return out; };
    const std::uint32_t base = renderer.bound_material(ms.material);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> b = cube_buckets();
    JAGE_CHECK(b.size() == 2 && b[0] == std::make_pair(base, 3u) && b[1].second == 1 && renderer.stats().derived_materials == 1);
    const std::uint32_t derived = b[1].first;
    JAGE_CHECK(renderer.materials().record(derived)->base_color[0] > 0.85f && renderer.materials().record(base)->base_color[0] < 0.65f);
    JAGE_CHECK(against_reference("material-override", dev->capabilities().backend, pixels) == 0);
    // a second instance naming the block joins the derived material's bucket
    world.get<rn::MaterialOverride>(ms.cubes[3])->block = ms.block;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    b = cube_buckets();
    JAGE_CHECK(b.size() == 2 && b[0] == std::make_pair(base, 2u) && b[1] == std::make_pair(derived, 2u));
    // a changed block rewrites the derived record in place; a changed material re-derives it
    renderer.property_block(ms.block)->set_color("_BaseColor", {0.1f, 0.1f, 0.9f, 1});
    JAGE_CHECK(renderer.runtime_material(ms.material)->set_float("_Smoothness", 0.8f));
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    JAGE_CHECK(cube_buckets()[1].first == derived && renderer.materials().record(derived)->base_color[2] > 0.85f && near(renderer.materials().record(derived)->smoothness, 0.8f, 1e-6f));
    // renderer.material: a copy of the bound material that this instance alone draws with
    const std::uint64_t instance = renderer.instance_material(world, ms.cubes[0]);
    JAGE_CHECK(instance != 0 && instance != ms.material && renderer.instance_material(world, ms.cubes[0]) == instance);
    float smoothness = 0;
    JAGE_CHECK(renderer.runtime_material(instance)->get_float("_Smoothness", smoothness) && near(smoothness, 0.8f, 1e-6f));
    // without the block the other three cubes are back in one bucket
    JAGE_CHECK(renderer.destroy_property_block(ms.block));
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    b = cube_buckets();
    JAGE_CHECK(b.size() == 2 && b[0] == std::make_pair(base, 3u) && b[1].second == 1 && b[1].first == renderer.bound_material(instance));
    jage::jobs::stop();
}

JAGE_TEST(runtime, render_texture_readback_into_a_texture_and_png_encode) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), frame, error));
    // ReadPixels into an sRGB texture, EncodeToPNG, decoded again
    std::vector<std::uint8_t> decoded;
    JAGE_CHECK(rn::camera_target_readback(renderer, cs, decoded, error) && decoded.size() == 64u * 64u * 4u);
    JAGE_CHECK(against_reference("readback", dev->capabilities().backend, decoded) == 0);
    // the bytes are the linear target encoded to sRGB
    jage::assets::Image target;
    JAGE_CHECK(renderer.read_render_texture(cs.render_texture, target));
    const auto* f = reinterpret_cast<const float*>(target.pixels.data());
    for (const std::size_t i : {std::size_t{0}, std::size_t{32 * 64 + 32}, std::size_t{63 * 64 + 10}}) {
        const std::uint8_t expected = static_cast<std::uint8_t>(std::lround(rn::linear_to_srgb(f[i * 4]) * 255.0f));
        JAGE_CHECK(std::abs(static_cast<int>(decoded[i * 4]) - static_cast<int>(expected)) <= 1);
    }
    // a rect into an offset of a smaller texture; the texture uploads and keeps its index
    const std::uint64_t small = renderer.create_texture("small", 32, 32, rn::TextureFormat::RGBAFloat, true, false);
    JAGE_CHECK(renderer.read_pixels(cs.render_texture, 24, 24, 16, 16, small, 8, 8));
    const sc::Color sampled = renderer.runtime_texture(small)->get_pixel(8 + 8, 8 + 8);
    JAGE_CHECK(near(sampled.r, f[(32 * 64 + 32) * 4], 1e-6f) && near(sampled.b, f[(32 * 64 + 32) * 4 + 2], 1e-6f));
    const std::uint32_t index = renderer.texture_index(small);
    JAGE_CHECK(index != 0 && renderer.apply_texture(small) && renderer.texture_index(small) == index);
    // the capture command: a named camera's render texture through `jage render --camera`
    const jage::test::TempDir dir_tmp_2("runtime-capture", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(make_camera_project(dir, error));
    const std::string out = p::join(dir, "minimap.png");
    p::ProcessResult res;
    const std::string_view capture[] = {"render", dir, "main", "--camera", "Minimap", "--out", out};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, capture, res) && res.stdout_text.find("camera Minimap: render texture 32x16") != std::string::npos && res.stdout_text.find("2 cameras") != std::string::npos);
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(out, bytes) && jage::assets::decode_image(bytes, img, error) && img.width == 32 && img.height == 16);
    // the default clear colour (0.1, 0.12, 0.15) in sRGB
    JAGE_CHECK(std::abs(img.pixels[0] - 89) <= 1 && std::abs(img.pixels[1] - 97) <= 1 && std::abs(img.pixels[2] - 108) <= 1);
    (void)p::remove_directory(dir);
    jage::jobs::stop();
}

namespace {
// Level 0 of a texture a shader may read, rows top-down, `bpp` bytes a texel.
bool texture_bytes(jage::rhi::Device& dev, jage::rhi::TextureHandle t, std::uint32_t w, std::uint32_t h, std::uint32_t bpp, std::vector<std::uint8_t>& out) {
    if (!t.valid()) return false;
    const std::uint32_t pitch = jage::rhi::texture_copy_pitch(w * bpp);
    jage::rhi::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * h;
    rb.memory = jage::rhi::MemoryKind::Readback;
    rb.usage = jage::rhi::BufferUsage::CopyDest;
    const jage::rhi::BufferHandle readback = dev.create_buffer(rb);
    jage::rhi::CommandList* cl = dev.create_command_list(jage::rhi::QueueType::Graphics, "runtime-texture-readback");
    cl->begin();
    const jage::rhi::TextureBarrier to_source[] = {{t, jage::rhi::ResourceState::ShaderRead, jage::rhi::ResourceState::CopySource}};
    cl->barrier(to_source, {});
    cl->copy_texture_to_buffer(t, jage::rhi::TextureRegion{}, readback, 0, pitch);
    const jage::rhi::TextureBarrier to_read[] = {{t, jage::rhi::ResourceState::CopySource, jage::rhi::ResourceState::ShaderRead}};
    cl->barrier(to_read, {});
    cl->end();
    jage::rhi::CommandList* lists[] = {cl};
    dev.wait(jage::rhi::QueueType::Graphics, dev.submit(jage::rhi::QueueType::Graphics, lists));
    const auto* bytes = static_cast<const std::uint8_t*>(dev.map(readback));
    out.assign(static_cast<std::size_t>(w) * h * bpp, 0);
    for (std::uint32_t y = 0; y < h && bytes != nullptr; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * w * bpp, bytes + static_cast<std::size_t>(y) * pitch, static_cast<std::size_t>(w) * bpp);
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    return bytes != nullptr;
}
// A runtime texture as the GPU holds it once its staged copies completed.
bool gpu_bytes(jage::rhi::Device& dev, rn::Renderer& renderer, std::uint64_t id, std::uint32_t w, std::uint32_t h, std::uint32_t bpp, std::vector<std::uint8_t>& out) {
    renderer.submit_texture_uploads();
    return texture_bytes(dev, renderer.texture_handle(id), w, h, bpp, out);
}
bool gpu_texels(jage::rhi::Device& dev, rn::Renderer& renderer, std::uint64_t id, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t>& out) { return gpu_bytes(dev, renderer, id, w, h, 4, out); }
// The native device with a submit the test has refused or a loss it has told, the copies themselves untouched.
class FailingUploadsDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    FailingUploadsDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "failing-uploads"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> l) override { if (refuse) ++refused; return ForwardingDevice::submit(q, l); }
    std::uint64_t refused_submits() const noexcept override { return refused; }
    std::string lost_reason() const override { return lost ? std::string("lost by the test") : std::string(); }
    bool supports_format(jage::rhi::Format f, std::uint32_t u) const noexcept override {
        if (no_r16 && f == jage::rhi::Format::R16Unorm) return false;
        return !(no_float32 && f == jage::rhi::Format::RGBA32Float) && ForwardingDevice::supports_format(f, u);
    }
    bool no_r16 = false;
    bool refuse = false, lost = false, no_float32 = false;
    std::uint64_t refused = 0;

private:
    jage::rhi::Capabilities caps_;
};
std::size_t texels_differing(const std::vector<std::uint8_t>& gpu, std::uint32_t w, std::uint32_t h, const std::function<rn::Color32(std::uint32_t, std::uint32_t)>& expected) {
    std::size_t differ = 0;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const rn::Color32 e = expected(x, y);
            const std::uint8_t* g = pixel(gpu, w, x, y);
            if (g[0] != e.r || g[1] != e.g || g[2] != e.b || g[3] != e.a) ++differ;
        }
    return differ;
}
// Two float blocks of one texture staged before one submit and read back in the device's float format: the channels that differ.
struct FloatBlocks { bool staged = false, half = false; std::size_t differ = 0; };
FloatBlocks float_blocks(jage::rhi::Device& dev, rn::Renderer& renderer) {
    FloatBlocks out;
    constexpr std::uint32_t kFw = 40, kFh = 24;
    const std::uint64_t fid = renderer.create_texture("two-blocks-float", kFw, kFh, rn::TextureFormat::RGBAFloat, true, false);
    rn::RuntimeTexture& f = *renderer.runtime_texture(fid);
    const jage::rhi::Format format = renderer.textures().format(rn::Renderer::texture_reference(fid));
    if (format != jage::rhi::Format::RGBA16Float && format != jage::rhi::Format::RGBA32Float) return out;
    out.half = format == jage::rhi::Format::RGBA16Float;
    const jage::schema::Color a{0.25f, 1.5f, -2.0f, 1.0f}, b{1024.0f, 0.125f, 3.0f, 0.5f};
    const std::vector<jage::schema::Color> block_a(3 * 2, a), block_b(4 * 5, b);
    const rn::TextureStore::RegionStats before = renderer.textures().region_stats();
    out.staged = f.set_pixels(1, 1, 3, 2, block_a) && renderer.apply_texture(fid) && f.set_pixels(30, 15, 4, 5, block_b) && renderer.apply_texture(fid);
    out.staged = out.staged && renderer.textures().region_stats().uploads == before.uploads + 2 && renderer.textures().region_stats().copied_bytes == before.copied_bytes + (3u * 2u + 4u * 5u) * 16u;
    const std::uint32_t bpp = out.half ? 8u : 16u;
    std::vector<std::uint8_t> gpu;
    if (!gpu_bytes(dev, renderer, fid, kFw, kFh, bpp, gpu) || gpu.size() != static_cast<std::size_t>(kFw) * kFh * bpp) { out.staged = false; return out; }
    for (std::uint32_t y = 0; y < kFh; ++y)
        for (std::uint32_t x = 0; x < kFw; ++x) {
            const bool in_a = x >= 1 && x < 4 && y >= 1 && y < 3, in_b = x >= 30 && x < 34 && y >= 15 && y < 20;
            const jage::schema::Color e = in_a ? a : in_b ? b : jage::schema::Color{0, 0, 0, 0};
            const float want[4] = {e.r, e.g, e.b, e.a};
            const std::uint8_t* g = gpu.data() + (static_cast<std::size_t>(y) * kFw + x) * bpp;
            for (std::size_t c = 0; c < 4; ++c) {
                if (out.half) { std::uint16_t got = 0; std::memcpy(&got, g + c * 2, 2); if (got != jage::assets::half_from_float(want[c])) ++out.differ; }
                else { float got = 0; std::memcpy(&got, g + c * 4, 4); if (got != want[c]) ++out.differ; }
            }
        }
    return out;
}
}  // namespace

// Bug: the black of a world without a screen camera, the rest around a camera's rect and a lower camera's picture were bytes copied into a half-float target.
JAGE_TEST(runtime, a_half_float_target_takes_every_camera_layout_when_the_scene_has_no_hdr) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-layouts-no-hdr", true);
    if (!jage::test::require_graphics_device(dev, "runtime camera layouts without HDR")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 128; settings.height = 64;
    settings.scene_hdr = false;
    settings.post = false;
    settings.display_transform = rn::TonemappingMode::None;
    r::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    const r::TextureHandle target = dev->create_texture(td);
    r::ResourceState state = r::ResourceState::Common;
    // the half floats of the right half's middle
    const auto right = [&](const char* what) {
        jage::rendergraph::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, state, "layout-target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, r::ResourceState::ShaderRead);
        state = r::ResourceState::ShaderRead;
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
        dev->wait_idle();
        std::vector<std::uint8_t> bytes;
        std::array<std::uint16_t, 4> px{};
        JAGE_CHECK(dev->lost_reason().empty() && texture_bytes(*dev, target, td.width, td.height, 8, bytes));
        if (bytes.size() == 128u * 64u * 8u) std::memcpy(px.data(), bytes.data() + (32 * 128 + 96) * 8, sizeof px);
        std::printf("    %s: %04x %04x %04x %04x, %u cameras\n", what, px[0], px[1], px[2], px[3], renderer.stats().cameras);
        return px;
    };
    const auto one = [](std::uint16_t half) { return half >= 0x3BF0 && half <= 0x3C08; };
    world.get<rn::Camera>(cs.main_camera)->viewport = {0, 0, 0.5f, 1};
    world.advance_tick();
    JAGE_CHECK((right("one camera on the left half") == std::array<std::uint16_t, 4>{}));  // transparent black
    const jage::ecs::Entity lower = spawn(world, {0, 0, 10}, {}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* lc = world.get<rn::Camera>(lower);
    lc->viewport = {0.5f, 0, 0.5f, 1}; lc->priority = -1; lc->layers = 0; lc->clear_flags = rn::CameraClearFlags::SolidColor; lc->clear_color = {0, 1, 0, 1};
    world.advance_tick();
    const auto green = right("a lower camera on the right half");
    JAGE_CHECK(green[0] == 0 && one(green[1]) && green[2] == 0);
    world.destroy(cs.main_camera);
    world.destroy(lower);
    world.advance_tick();
    const auto black = right("cameras of textures alone");
    JAGE_CHECK(black[0] == 0 && black[1] == 0 && black[2] == 0 && one(black[3]));
    dev->destroy(target);
    jage::jobs::stop();
}

JAGE_TEST(runtime, packed_pixels_keep_precision_through_blocks_and_encode_opaque) {
    using F = rn::TextureFormat;
    rn::RuntimeTexture height(2, 2, F::R16);
    height.set_pixel(1, 0, {0.5f, 1, 1, 0});
    height.set_pixel(0, 1, {1.5f, 0, 0, 0});
    const auto bytes = height.bytes();
    JAGE_CHECK(height.linear() && bytes.size() == 8 && bytes[2] == 0 && bytes[3] == 128 && bytes[4] == 255 && bytes[5] == 255);
    JAGE_CHECK(height.get_pixel(1, 0).r == 32768.0f / 65535.0f);
    rn::RuntimeTexture field(3, 2, F::RG16Float);
    const jage::schema::Color block[] = {{-0.125f, 4, 1, 0}, {0.5f, 0.25f, 1, 0}};
    JAGE_CHECK(field.set_pixels(1, 1, 2, 1, block));
    const auto pixels = field.get_pixels(1, 1, 2, 1);
    JAGE_CHECK(field.bytes().size() == 24 && pixels.size() == 2 && pixels[0].r == -0.125f && pixels[0].g == 4 && pixels[1].b == 0 && pixels[1].a == 1);
    const auto rect = field.rgba8_rect(1, 1, 2, 1);
    JAGE_CHECK((rect == std::vector<std::uint8_t>{0, 255, 0, 255, 128, 64, 0, 255}));
    jage::assets::Image decoded;
    std::string error;
    rn::RuntimeTexture loaded;
    JAGE_CHECK(loaded.load_image(field.encode_texture(), error) && loaded.format() == F::RG16Float && loaded.get_pixel(1, 1).g == 4);
    JAGE_CHECK(jage::assets::decode_image_rgba8(field.encode_png(), decoded, error) && decoded.pixels == field.rgba8().pixels);
    JAGE_CHECK(jage::assets::decode_image_rgba8(height.encode_jpeg(), decoded, error) && decoded.width == 2);
    jage::core::json::Value asset;
    jage::core::json::ParseError pe;
    std::uint32_t w = 0, h = 0;
    F format{};
    JAGE_CHECK(jage::core::json::parse(R"({"jage-render-texture":1,"width":5,"height":3,"format":"R16Float"})", asset, pe));
    JAGE_CHECK(rn::parse_render_texture_asset(asset, w, h, error, &format) && w == 5 && h == 3 && format == F::R16Float);
    JAGE_CHECK(jage::core::json::parse(R"({"jage-render-texture":1,"width":5,"height":3,"format":"R15"})", asset, pe));
    JAGE_CHECK(!rn::parse_render_texture_asset(asset, w, h, error));
}

JAGE_TEST(runtime, an_unfilterable_height_map_keeps_one_channel_in_a_supported_float_format) {
    namespace r = jage::rhi;
    auto inner = jage::test::try_create_native_device("runtime-height-fallback", true);
    if (!jage::test::require_graphics_device(inner, "runtime renderer")) return;
    const auto caps = inner->capabilities();
    FailingUploadsDevice dev(std::move(inner), caps);
    dev.no_r16 = true;
    rn::TextureStore store(dev);
    jage::assets::TextureFile file;
    file.width = 2;
    file.height = 1;
    file.format = rn::TextureFormat::R16;
    file.rgba8 = {0, 0, 255, 255};
    rn::TextureStore::TextureLevels chain;
    JAGE_CHECK(store.levels_of(file, chain));
    const auto usage = r::TextureUsage::Sampled | r::TextureUsage::SampledLinear;
    const auto expected = dev.supports_format(r::Format::R32Float, usage) ? r::Format::R32Float : r::Format::R16Float;
    JAGE_CHECK(chain.full.format == expected && chain.levels.size() == 1 && chain.levels.front().size() == 2 * r::format_bytes_per_block(expected));
    JAGE_CHECK(store.add_packed("height", file) != 0 && store.format("height") == expected);
}

JAGE_TEST(runtime, a_float_height_map_uses_red_in_materials_and_overrides) {
    auto dev = jage::test::try_create_native_device("runtime-height-channel", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore materials(*dev);
    jage::assets::TextureFile file;
    file.width = file.height = 1;
    file.format = rn::TextureFormat::R16Float;
    file.rgba8 = {0, 0x38};
    JAGE_CHECK(textures.add_packed("height", file) != 0);
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.textures["_ParallaxMap"] = "height";
    std::vector<std::string> issues;
    const auto index = rn::add_material_asset(materials, textures, "relief", lit, {}, issues);
    const auto* material = materials.record(index);
    rn::GpuMaterial instance{};
    rn::PropertyBlock block;
    block.set_texture("_ParallaxMap", "height");
    block.apply(instance, textures, issues);
    const auto red = [](const rn::GpuMaterial& m) { return (m.features & rn::GpuMaterial::kFeatureParallaxRed) != 0; };
    JAGE_CHECK(issues.empty() && material && material->parallax_map && instance.parallax_map);
    std::printf("    float height reads red: material=%d override=%d\n", material && red(*material), red(instance));
    JAGE_CHECK(material && red(*material) && red(instance));
    file.format = rn::TextureFormat::RG16Float;
    file.rgba8 = {0, 0, 0, 0x38};
    JAGE_CHECK(textures.add_packed("pair", file) != 0);
    block.set_texture("_ParallaxMap", "pair");
    block.apply(instance, textures, issues);
    JAGE_CHECK(issues.empty() && instance.parallax_map && !red(instance));
    // with the height in the mask another mask brings its height along, and a height map of its own is not read
    rn::GpuMaterial masked{};
    masked.features = rn::GpuMaterial::kFeatureParallaxMask;
    block.set_texture("_MetallicGlossMap", "pair");
    block.set_texture("_ParallaxMap", "height");
    block.apply(masked, textures, issues);
    JAGE_CHECK(issues.empty() && masked.metallic_gloss_map == textures.find("pair") && masked.parallax_map == masked.metallic_gloss_map && !red(masked));
}

JAGE_TEST(runtime, packed_storage_survives_the_first_draw_and_uploads_only_the_block) {
    namespace r = jage::rhi;
    using F = rn::TextureFormat;
    auto dev = jage::test::try_create_native_device("runtime-packed", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    auto live = [&](std::string_view name) {
        std::uint64_t total = 0;
        for (const auto& m : dev->memory_by_name())
            if (!m.deferred && m.kind == r::MemoryUse::Kind::Texture && m.name == name) total += m.bytes;
        return total;
    };
    constexpr std::uint32_t side = 1024;
    auto payload = [](const r::TextureDesc& desc) {
        return static_cast<std::uint64_t>(desc.width) * desc.height * r::format_bytes_per_block(desc.format);
    };
    // Measure the driver's allocation for exactly one level, including its own alignment and metadata.
    auto allocation = [&](r::Format format, std::uint32_t usage) {
        r::TextureDesc desc;
        desc.width = desc.height = side;
        desc.format = format;
        desc.usage = usage;
        desc.name = "packed-reference";
        const auto texture = dev->create_texture(desc);
        const auto bytes = live(desc.name);
        JAGE_CHECK(texture.valid() && bytes >= payload(desc));
        dev->destroy(texture);
        return bytes;
    };
    struct Case { F format; const char* name; std::uint32_t stride; r::Format storage; };
    const Case cases[] = {{F::R8, "R8", 1, r::Format::R8Unorm}, {F::RG8, "RG8", 2, r::Format::RG8Unorm},
        {F::R16, "R16", 2, r::Format::R16Unorm}, {F::R16Float, "R16Float", 2, r::Format::R16Float}, {F::RG16Float, "RG16Float", 4, r::Format::RG16Float}};
    for (const auto& c : cases) {
        const auto initial = live("runtime-texture"), drawable = live("drawable-runtime-texture");
        const auto id = renderer.create_texture(c.name, side, side, c.format, true, false);
        auto* cpu = renderer.runtime_texture(id);
        JAGE_CHECK(id != 0 && cpu != nullptr);
        if (!cpu) continue;
        const auto bytes = cpu->bytes().size();
        const auto gpu = live("runtime-texture") - initial;
        const auto expected = static_cast<std::uint64_t>(side) * side * c.stride;
        const auto sampled = dev->texture_desc(renderer.texture_handle(id));
        JAGE_CHECK(bytes == expected && sampled.mips == 1);
        const auto usage = r::TextureUsage::Sampled | r::TextureUsage::SampledLinear;
        if (dev->supports_format(c.storage, usage)) {
            JAGE_CHECK(sampled.format == c.storage && payload(sampled) == expected);
            JAGE_CHECK(gpu == allocation(c.storage, sampled.usage));
        }
        const auto before = renderer.textures().region_stats();
        const std::vector<rn::Color32> block(15, {128, 64, 84, 0});
        JAGE_CHECK(cpu->set_pixels32(7, 9, 5, 3, block) && renderer.apply_texture(id, {7, 9, 5, 3}));
        const auto copied = renderer.textures().region_stats().copied_bytes - before.copied_bytes;
        JAGE_CHECK(copied == 15u * c.stride);
        const rn::TextureClipRect clip{5, 9, 1, 1};
        JAGE_CHECK(renderer.clear_texture(id, {0.25f, 0.75f, 1, 1}, 0, rn::TextureMaskChannel::Alpha, &clip));
        const auto target = dev->texture_desc(renderer.drawable_texture_handle(id));
        const auto painted = live("drawable-runtime-texture") - drawable;
        std::printf("    packed %s cpu=%zu gpu=%llu painted=%llu block=%llu allocated=%llu painted_allocated=%llu\n", c.name, bytes,
                    static_cast<unsigned long long>(payload(sampled)), static_cast<unsigned long long>(payload(target)), static_cast<unsigned long long>(copied),
                    static_cast<unsigned long long>(gpu), static_cast<unsigned long long>(painted));
        if (dev->supports_format(c.storage, usage | r::TextureUsage::RenderTarget)) {
            JAGE_CHECK(target.format == c.storage && payload(target) == expected);
            JAGE_CHECK(painted == allocation(c.storage, target.usage));
        }
        JAGE_CHECK(cpu->bytes().size() == expected && target.mips == 1);
        const auto req = renderer.request_texture_readback(id, 5, 9, 3, 1);
        dev->wait_idle();
        renderer.pump_texture_readbacks();
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> result;
        JAGE_CHECK(renderer.poll_texture_readback(req, w, h, result) == 1 && w == 3 && h == 1);
        JAGE_CHECK(result.size() == 12 && result[0] == 64 && result[4] == 0 && result[8] == 128 && result[11] == 255);
        JAGE_CHECK(renderer.destroy_texture(id));
    }
    JAGE_CHECK(dev->gpu_errors() == 0);
}

namespace {
void packed_samples_on(jage::rhi::Device& dev, const char* backend) {
    namespace r = jage::rhi;
    using F = rn::TextureFormat;
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const auto rt = renderer.create_render_texture("channel-samples", 4, 4);
    for (const auto format : {F::R8, F::RG8}) {
        const auto id = renderer.create_texture("channel-values", 4, 4, format, false, true);
        auto* t = renderer.runtime_texture(id);
        JAGE_CHECK(t && t->set_pixels32(std::vector<rn::Color32>(16, {51, 153, 255, 0})) && renderer.apply_texture(id));
        const auto key = rn::Renderer::texture_reference(id);
        std::string slot;
        JAGE_CHECK(renderer.textures().holds(key, 4, slot) && slot == key);
        for (int step = 0; step < 2; ++step) {
            if (step == 1) {
                const rn::TextureClipRect clip{3, 3, 1, 1};
                JAGE_CHECK(renderer.clear_texture(id, {1, 0, 1, 1}, 0, rn::TextureMaskChannel::Alpha, &clip));
            }
            jage::assets::Image img;
            JAGE_CHECK(renderer.blit(id, rt) && renderer.read_render_texture(rt, img));
            float pixel[4]{};
            if (img.pixels.size() >= sizeof pixel) std::memcpy(pixel, img.pixels.data(), sizeof pixel);
            const auto actual = dev.texture_desc(renderer.texture_handle(id)).format;
            const auto usage = r::TextureUsage::Sampled | r::TextureUsage::SampledLinear | (step == 1 ? r::TextureUsage::RenderTarget : 0u);
            const auto native = format == F::RG8 ? r::Format::RG8Unorm : r::Format::R8Unorm;
            if (dev.supports_format(native, usage)) JAGE_CHECK(actual == native);
            std::printf("    %s %s %s reads %.4f %.4f %.4f %.4f\n", backend, step ? "painted" : "sampled", r::format_name(actual).data(),
                        static_cast<double>(pixel[0]), static_cast<double>(pixel[1]), static_cast<double>(pixel[2]), static_cast<double>(pixel[3]));
            JAGE_CHECK(std::abs(pixel[0] - 0.2f) < 0.005f && std::abs(pixel[1] - (format == F::RG8 ? 0.6f : 0.0f)) < 0.005f && pixel[2] == 0 && pixel[3] == 1);
        }
        JAGE_CHECK(renderer.destroy_texture(id));
    }
    const auto brush = renderer.create_render_texture("packed-brush", 6, 1, F::RG8);
    const auto mat = renderer.create_material("packed-copy", rn::RuntimeMaterial("Unlit"));
    JAGE_CHECK(renderer.blit(rt, brush, mat, 0));
    JAGE_CHECK(renderer.release_render_texture(brush) && renderer.bind_render_texture(brush, 6, 1));
    JAGE_CHECK(dev.texture_desc(renderer.texture_handle(brush)).format == r::Format::RG8Unorm);
    JAGE_CHECK(renderer.clear_texture(brush, {0.4f, 0.8f, 0, 1}));
    const float expected[] = {0.5f, 0.7f, 0.2f, 0.4f, 0.32f, 0.3f};
    for (std::uint32_t i = 0; i < 6; ++i) {
        const rn::TextureClipRect clip{static_cast<std::int32_t>(i), 0, 1, 1};
        JAGE_CHECK(renderer.clear_texture(brush, {0.6f, 0.1f, 1, 0.5f}, 0, rn::TextureMaskChannel::Alpha, &clip, static_cast<rn::TextureBlendMode>(i)));
    }
    jage::assets::Image image;
    JAGE_CHECK(renderer.read_render_texture(brush, image) && image.pixels.size() == 96);
    for (std::size_t i = 0; i < 6 && image.pixels.size() == 96; ++i) {
        float c[4];
        std::memcpy(c, image.pixels.data() + i * 16, 16);
        JAGE_CHECK(std::abs(c[0] - expected[i]) < 0.006f && c[2] == 0 && c[3] == 1);
    }
    JAGE_CHECK(dev.gpu_errors() == 0);
}
}  // namespace

JAGE_TEST(runtime, packed_textures_sample_with_opaque_alpha_and_blend_on_the_device) {
    auto dev = jage::test::try_create_native_device("runtime-channel-sampling", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    packed_samples_on(*dev, "native");
    dev.reset();
    for (const auto cls : {jage::rhi::DeviceClass::Gl30, jage::rhi::DeviceClass::Gl31}) {
        auto gl = jage::test::create_gles_device(cls, "channel sampling");
        if (!gl) break;
        packed_samples_on(*gl, cls == jage::rhi::DeviceClass::Gl30 ? "gl30" : "gl31");
    }
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_vertex_shader_sees_each_low_light_height_step) {
    namespace r = jage::rhi;
    auto dev = jage::test::try_create_native_device("runtime-vertex-height", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const auto id = renderer.create_texture("slope", 16, 1, rn::TextureFormat::R16, true, false);
    auto* height = renderer.runtime_texture(id);
    JAGE_CHECK(height && height->bytes().size() == 32);
    if (!height || height->bytes().size() != 32) return;
    for (std::uint32_t x = 0; x < 16; ++x) height->set_pixel(x, 0, {static_cast<float>(256 + x) / 65535.0f, 0, 0, 0});
    JAGE_CHECK(renderer.apply_texture(id));
    renderer.submit_texture_uploads();
    rn::Renderer::Shader vs, fs;
    const auto file = JAGE_RENDERER_FIXTURES "/shaders/height_steps.slang";
    auto build = [&](const char* entry, r::ShaderStage stage, rn::Renderer::Shader& out) {
        auto request = rn::shader_request(*dev, file, entry, stage, {}, {}, std::source_location::current());
        request.search_paths.emplace_back(JAGE_RENDERER_FIXTURES "/shaders");
        out.result = jage::shaders::compile(request);
        return rn::create_shader_object(*dev, file, entry, stage, out, error);
    };
    if (!build("vsSteps", r::ShaderStage::Vertex, vs) || !build("fsSteps", r::ShaderStage::Fragment, fs)) {
        std::printf("    height steps: %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "vertex-height";
    const auto pipe = dev->create_graphics_pipeline(pd);
    JAGE_CHECK(pipe.valid());
    if (!pipe.valid()) return;
    r::TextureDesc td;
    td.width = 16; td.height = 1;
    td.format = pd.color_formats[0];
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource | r::TextureUsage::Sampled;
    const auto dest = dev->create_texture(td);
    auto* list = dev->create_command_list(r::QueueType::Graphics, "vertex-height");
    list->begin();
    const r::TextureBarrier begin[] = {{dest, r::ResourceState::Common, r::ResourceState::RenderTarget}};
    list->barrier(begin, {});
    r::RenderPassDesc pass;
    pass.color_count = 1;
    pass.colors[0].texture = dest;
    pass.colors[0].load = r::LoadOp::Clear;
    list->begin_render_pass(pass);
    list->set_pipeline(pipe);
    list->set_parameter_texture(r::BindingKind::Texture, vs.slot("gHeight"), renderer.texture_handle(id), {0, 1});
    list->set_viewport({0, 0, 16, 1, 0, 1});
    list->set_scissor({0, 0, 16, 1});
    list->draw(6 * 16, 1, 0, 0);
    list->end_render_pass();
    const r::TextureBarrier end[] = {{dest, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead}};
    list->barrier(end, {});
    list->end();
    r::CommandList* lists[] = {list};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(texture_bytes(*dev, dest, 16, 1, 4, pixels) && pixels.size() == 64);
    std::size_t exact = 0;
    for (std::size_t x = 0; x < 16 && pixels.size() == 64; ++x) if (pixels[x * 4] == x * 16) ++exact;
    std::printf("    height steps: %zu of 16 exact\n", exact);
    JAGE_CHECK(exact == 16);
    dev->destroy_command_list(list);
    dev->destroy(dest);
    dev->destroy(pipe);
    JAGE_CHECK(dev->gpu_errors() == 0);
}

// Creation copies no texel from the CPU: the GPU texture is filled from the store's tile, transparent black or opaque black for R8.
JAGE_TEST(runtime, a_created_runtime_texture_is_filled_on_the_gpu_without_an_upload) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const rn::TextureStore::RegionStats before = renderer.textures().region_stats();
    const std::uint64_t serial = renderer.texture_uploads_requested();
    const std::uint64_t plain = renderer.create_texture("made-empty", 600, 300, rn::TextureFormat::RGBA8, true, false);
    const std::uint64_t red = renderer.create_texture("made-empty-r8", 300, 600, rn::TextureFormat::R8, true, false);
    const std::uint64_t chained = renderer.create_texture("made-empty-chain", 64, 64, rn::TextureFormat::RGBA8, true, true);
    const rn::TextureStore::RegionStats after = renderer.textures().region_stats();
    JAGE_CHECK(plain != 0 && red != 0 && chained != 0 && renderer.texture_index(plain) != 0 && renderer.texture_index(red) != 0);
    JAGE_CHECK(after.copied_bytes == before.copied_bytes && after.uploads == before.uploads && after.buffers == before.buffers && after.filled == before.filled + 3);
    JAGE_CHECK(renderer.textures().mip_count(rn::Renderer::texture_reference(chained)) == 7);
    JAGE_CHECK(renderer.texture_uploads_requested() == serial + 3 && !renderer.texture_uploads_done(serial + 3));
    std::vector<std::uint8_t> gpu;
    JAGE_CHECK(gpu_texels(*dev, renderer, plain, 600, 300, gpu) && texels_differing(gpu, 600, 300, [](std::uint32_t, std::uint32_t) { return rn::Color32{0, 0, 0, 0}; }) == 0);
    JAGE_CHECK(gpu_bytes(*dev, renderer, red, 300, 600, 1, gpu) && std::all_of(gpu.begin(), gpu.end(), [](auto v) { return v == 0; }));
    // the completion: read at the next submit after the copies ended
    dev->wait_idle();
    renderer.submit_texture_uploads();
    JAGE_CHECK(renderer.texture_uploads_done(serial + 3));
    // an apply with nothing written stages nothing
    JAGE_CHECK(renderer.apply_texture(plain) && renderer.textures().region_stats().uploads == before.uploads && renderer.texture_uploads_requested() == serial + 3);
}

// An apply copies the written block and nothing else, and a block apply leaves texels written outside it on the CPU.
JAGE_TEST(runtime, an_apply_uploads_only_the_block_written_since_the_last_one) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    constexpr std::uint32_t kW = 96, kH = 64;
    const std::uint64_t id = renderer.create_texture("block-upload", kW, kH, rn::TextureFormat::RGBA8, true, false);
    rn::RuntimeTexture& t = *renderer.runtime_texture(id);
    const auto ramp = [](std::uint32_t x, std::uint32_t y) { return rn::Color32{static_cast<std::uint8_t>(x), static_cast<std::uint8_t>(y), 7, 255}; };
    std::vector<rn::Color32> all(static_cast<std::size_t>(kW) * kH);
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) all[static_cast<std::size_t>(y) * kW + x] = ramp(x, y);
    const rn::TextureStore::RegionStats made = renderer.textures().region_stats();
    JAGE_CHECK(t.set_pixels32(all) && t.dirty() == (rn::TextureRect{0, 0, kW, kH}) && renderer.apply_texture(id) && t.dirty().empty());
    JAGE_CHECK(renderer.textures().region_stats().copied_bytes == made.copied_bytes + std::uint64_t{kW} * kH * 4);
    std::vector<std::uint8_t> gpu;
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, ramp) == 0);
    // two writes: their bounding block of 12 x 9 texels is what the apply copies
    const std::vector<rn::Color32> white(4 * 3, rn::Color32{255, 255, 255, 255});
    JAGE_CHECK(t.set_pixels32(20, 10, 4, 3, white) && t.set_pixels32(28, 16, 4, 3, white) && t.dirty() == (rn::TextureRect{20, 10, 12, 9}));
    const rn::TextureStore::RegionStats whole = renderer.textures().region_stats();
    const std::uint32_t index = renderer.texture_index(id);
    JAGE_CHECK(renderer.apply_texture(id) && renderer.texture_index(id) == index);
    const rn::TextureStore::RegionStats block = renderer.textures().region_stats();
    JAGE_CHECK(block.copied_bytes == whole.copied_bytes + 12u * 9u * 4u && block.uploads == whole.uploads + 1);
    const auto written = [&](std::uint32_t x, std::uint32_t y) {
        const bool first = x >= 20 && x < 24 && y >= 10 && y < 13, second = x >= 28 && x < 32 && y >= 16 && y < 19;
        return first || second ? rn::Color32{255, 255, 255, 255} : ramp(x, y);
    };
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, written) == 0);
    // a block apply: the texels written outside the block stay on the CPU until an apply takes them
    const std::vector<rn::Color32> green(8 * 8, rn::Color32{0, 255, 0, 255});
    JAGE_CHECK(t.set_pixels32(0, 0, 8, 8, green) && t.set_pixels32(80, 50, 8, 8, green));
    JAGE_CHECK(renderer.apply_texture(id, rn::TextureRect{80, 50, 8, 8}) && !t.dirty().empty());
    JAGE_CHECK(renderer.textures().region_stats().copied_bytes == block.copied_bytes + 8u * 8u * 4u);
    const auto half = [&](std::uint32_t x, std::uint32_t y) { return x >= 80 && x < 88 && y >= 50 && y < 58 ? rn::Color32{0, 255, 0, 255} : written(x, y); };
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, half) == 0);
    JAGE_CHECK(renderer.apply_texture(id) && t.dirty().empty());
    const auto both = [&](std::uint32_t x, std::uint32_t y) { return x < 8 && y < 8 ? rn::Color32{0, 255, 0, 255} : half(x, y); };
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, both) == 0);
}

// The bytes an apply copies on the calling thread follow the block written, not the texture: the same for 64 x 64 and 2048 x 2048.
JAGE_TEST(runtime, the_bytes_an_apply_copies_do_not_grow_with_the_texture) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::vector<rn::Color32> block(16 * 16, rn::Color32{9, 8, 7, 255});
    std::uint64_t copied[2] = {0, 0}, uploads[2] = {0, 0};
    const std::uint32_t sides[2] = {64, 2048};
    for (int i = 0; i < 2; ++i) {
        const std::uint64_t id = renderer.create_texture(i == 0 ? "cost-small" : "cost-large", sides[i], sides[i], rn::TextureFormat::RGBA8, true, false);
        JAGE_CHECK(id != 0);
        renderer.submit_texture_uploads();
        const rn::TextureStore::RegionStats before = renderer.textures().region_stats();
        JAGE_CHECK(renderer.runtime_texture(id)->set_pixels32(sides[i] - 16, sides[i] - 16, 16, 16, block) && renderer.apply_texture(id));
        const rn::TextureStore::RegionStats after = renderer.textures().region_stats();
        copied[i] = after.copied_bytes - before.copied_bytes;
        uploads[i] = after.uploads - before.uploads;
        std::vector<std::uint8_t> gpu;
        JAGE_CHECK(gpu_texels(*dev, renderer, id, sides[i], sides[i], gpu) && pixel(gpu, sides[i], sides[i] - 1, sides[i] - 1)[0] == 9 && pixel(gpu, sides[i], sides[i] - 17, sides[i] - 17)[3] == 0);
    }
    std::printf("    a 16 x 16 block: %llu bytes copied for 64 x 64, %llu for 2048 x 2048\n", static_cast<unsigned long long>(copied[0]), static_cast<unsigned long long>(copied[1]));
    JAGE_CHECK(copied[0] == 16u * 16u * 4u && copied[1] == copied[0] && uploads[0] == 1 && uploads[1] == 1);
    // the staging of the blocks is reused once their copies completed
    dev->wait_idle();
    const std::uint64_t buffers = renderer.textures().region_stats().buffers;
    const std::uint64_t again = renderer.create_texture("cost-again", 64, 64, rn::TextureFormat::RGBA8, true, false);
    JAGE_CHECK(renderer.runtime_texture(again)->set_pixels32(0, 0, 16, 16, block) && renderer.apply_texture(again) && renderer.textures().region_stats().buffers == buffers);
}

// A texture with a mip chain written and applied before its first submit: the chain replaces the staged fill and starts from the texture's first state.
JAGE_TEST(runtime, a_mip_chain_written_in_the_frame_it_was_made_reaches_the_gpu) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    constexpr std::uint32_t kW = 64, kH = 32;
    const std::uint64_t errors = dev->gpu_errors();
    const std::uint64_t id = renderer.create_texture("chain-same-frame", kW, kH, rn::TextureFormat::RGBA8, true, true);
    rn::RuntimeTexture& t = *renderer.runtime_texture(id);
    const auto ramp = [](std::uint32_t x, std::uint32_t y) { return rn::Color32{static_cast<std::uint8_t>(x * 3), static_cast<std::uint8_t>(y * 5), 11, 255}; };
    std::vector<rn::Color32> all(static_cast<std::size_t>(kW) * kH);
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) all[static_cast<std::size_t>(y) * kW + x] = ramp(x, y);
    const rn::TextureStore::RegionStats made = renderer.textures().region_stats();
    JAGE_CHECK(t.set_pixels32(all) && renderer.apply_texture(id) && t.dirty().empty());
    JAGE_CHECK(renderer.textures().region_stats().uploads == made.uploads && renderer.textures().mip_count(rn::Renderer::texture_reference(id)) == 7);
    std::vector<std::uint8_t> gpu;
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, ramp) == 0);
    // a block written later: the whole chain again, from the shader readable state
    const std::vector<rn::Color32> white(4 * 4, rn::Color32{255, 255, 255, 255});
    JAGE_CHECK(t.set_pixels32(8, 8, 4, 4, white) && renderer.apply_texture(id));
    const auto written = [&](std::uint32_t x, std::uint32_t y) { return x >= 8 && x < 12 && y >= 8 && y < 12 ? rn::Color32{255, 255, 255, 255} : ramp(x, y); };
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, written) == 0);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == errors);
}

// Two blocks of one texture that do not cover each other, staged before one submit: both copies run, the second from the state the first left, for RGBA8 and for a float texture in the device's float format.
JAGE_TEST(runtime, two_blocks_of_one_texture_staged_before_one_submit_both_reach_the_gpu) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    constexpr std::uint32_t kW = 96, kH = 64;
    const std::uint64_t errors = dev->gpu_errors();
    const std::vector<rn::Color32> red(8 * 6, rn::Color32{255, 0, 0, 255}), blue(5 * 7, rn::Color32{0, 0, 255, 255});
    const auto expected = [](std::uint32_t x, std::uint32_t y) {
        if (x >= 4 && x < 12 && y >= 2 && y < 8) return rn::Color32{255, 0, 0, 255};
        if (x >= 70 && x < 75 && y >= 50 && y < 57) return rn::Color32{0, 0, 255, 255};
        return rn::Color32{0, 0, 0, 0};
    };
    // case 0: the fill and both blocks in one submit; case 1: the blocks alone on a texture already shader readable
    for (int submitted_first = 0; submitted_first < 2; ++submitted_first) {
        const std::uint64_t id = renderer.create_texture(submitted_first == 0 ? "two-blocks" : "two-blocks-later", kW, kH, rn::TextureFormat::RGBA8, true, false);
        rn::RuntimeTexture& t = *renderer.runtime_texture(id);
        if (submitted_first != 0) renderer.submit_texture_uploads();
        const rn::TextureStore::RegionStats before = renderer.textures().region_stats();
        JAGE_CHECK(t.set_pixels32(4, 2, 8, 6, red) && renderer.apply_texture(id));
        JAGE_CHECK(t.set_pixels32(70, 50, 5, 7, blue) && renderer.apply_texture(id));
        const rn::TextureStore::RegionStats after = renderer.textures().region_stats();
        JAGE_CHECK(after.uploads == before.uploads + 2 && after.copied_bytes == before.copied_bytes + (8u * 6u + 5u * 7u) * 4u);
        std::vector<std::uint8_t> gpu;
        JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, expected) == 0);
    }
    // a float texture: the blocks arrive as the device's float format holds them
    const FloatBlocks floats = float_blocks(*dev, renderer);
    std::printf("    float texture as %s: %zu channels differ\n", floats.half ? "RGBA16Float" : "RGBA32Float", floats.differ);
    JAGE_CHECK(floats.staged && floats.differ == 0);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == errors);
}

// A device without a filtered 32-bit float format holds a float texture as halves: a block's floats are converted on the way into staging.
JAGE_TEST(runtime, a_float_block_reaches_a_device_without_filtered_float32_as_halves) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(native, "runtime renderer")) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    FailingUploadsDevice dev(std::move(native), caps);
    dev.no_float32 = true;
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t errors = dev.gpu_errors();
    const FloatBlocks floats = float_blocks(dev, renderer);
    std::printf("    float texture as %s: %zu channels differ\n", floats.half ? "RGBA16Float" : "RGBA32Float", floats.differ);
    JAGE_CHECK(floats.staged && floats.half && floats.differ == 0);
    dev.wait_idle();
    JAGE_CHECK(dev.gpu_errors() == errors);
}

// An id made again at its size and not written takes the fill on the GPU, no texel from the CPU, and a block written after it lands on top.
JAGE_TEST(runtime, a_texture_made_again_is_filled_on_the_gpu_without_an_upload) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    // 50 tiles of the mean: a whole write is summed by the job workers
    if (!jage::jobs::started()) jage::jobs::start();
    constexpr std::uint32_t kW = 600, kH = 280;
    const std::uint64_t id = renderer.create_texture("made-again", kW, kH, rn::TextureFormat::RGBA8, true, false);
    const std::vector<rn::Color32> grey(static_cast<std::size_t>(kW) * kH, rn::Color32{90, 90, 90, 255});
    JAGE_CHECK(renderer.runtime_texture(id)->set_pixels32(grey) && renderer.apply_texture(id));
    std::vector<std::uint8_t> gpu;
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, [](std::uint32_t, std::uint32_t) { return rn::Color32{90, 90, 90, 255}; }) == 0);
    JAGE_CHECK(std::abs(renderer.textures().mean(renderer.texture_index(id)).rgba[0] - 90.0f / 255.0f) < 1e-5f);
    const rn::TextureStore::RegionStats before = renderer.textures().region_stats();
    const std::uint32_t index = renderer.texture_index(id);
    const std::uint64_t serial = renderer.texture_uploads_requested();
    JAGE_CHECK(renderer.create_texture("made-again", kW, kH, rn::TextureFormat::RGBA8, true, false, id) == id && renderer.texture_index(id) == index);
    const rn::TextureStore::RegionStats cleared = renderer.textures().region_stats();
    JAGE_CHECK(cleared.copied_bytes == before.copied_bytes && cleared.uploads == before.uploads && cleared.filled == before.filled + 1);
    JAGE_CHECK(renderer.texture_uploads_requested() == serial + 1 && renderer.runtime_texture(id)->dirty().empty() && renderer.runtime_texture(id)->blank());
    JAGE_CHECK(renderer.textures().mean(index).rgba[0] == 0.0f && renderer.textures().mean(index).rgba[3] == 0.0f);
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, [](std::uint32_t, std::uint32_t) { return rn::Color32{0, 0, 0, 0}; }) == 0);
    // made again and a block written before the submit: the fill, then the block
    JAGE_CHECK(renderer.runtime_texture(id)->set_pixels32(grey) && renderer.apply_texture(id));
    JAGE_CHECK(renderer.create_texture("made-again", kW, kH, rn::TextureFormat::RGBA8, true, false, id) == id);
    const std::vector<rn::Color32> white(10 * 10, rn::Color32{255, 255, 255, 255});
    const rn::TextureStore::RegionStats again = renderer.textures().region_stats();
    JAGE_CHECK(renderer.runtime_texture(id)->set_pixels32(100, 200, 10, 10, white) && renderer.apply_texture(id));
    JAGE_CHECK(renderer.textures().region_stats().copied_bytes == again.copied_bytes + 10u * 10u * 4u);
    const auto block = [](std::uint32_t x, std::uint32_t y) { return x >= 100 && x < 110 && y >= 200 && y < 210 ? rn::Color32{255, 255, 255, 255} : rn::Color32{0, 0, 0, 0}; };
    JAGE_CHECK(gpu_texels(*dev, renderer, id, kW, kH, gpu) && texels_differing(gpu, kW, kH, block) == 0);
    // made again at another size: a new GPU texture, filled, and nothing left dirty for the next apply to clear a second time
    const rn::TextureStore::RegionStats resized = renderer.textures().region_stats();
    const std::uint64_t other = renderer.create_texture("made-again-other", 64, 64, rn::TextureFormat::RGBA8, true, false);
    JAGE_CHECK(renderer.create_texture("made-again-other", 80, 48, rn::TextureFormat::RGBA8, true, false, other) == other && renderer.runtime_texture(other)->dirty().empty());
    JAGE_CHECK(renderer.apply_texture(other) && renderer.textures().region_stats().filled == resized.filled + 2 && renderer.textures().region_stats().copied_bytes == resized.copied_bytes);
    JAGE_CHECK(gpu_texels(*dev, renderer, other, 80, 48, gpu) && texels_differing(gpu, 80, 48, [](std::uint32_t, std::uint32_t) { return rn::Color32{0, 0, 0, 0}; }) == 0);
    // the mean an apply hands the store is the one of the texels the texture holds: 100 white texels of 168000
    const rn::TextureMean mean = renderer.textures().mean(index);
    JAGE_CHECK(mean.known && std::abs(mean.rgba[0] - 100.0f / 168000.0f) < 1e-7f && std::abs(mean.rgba[3] - 100.0f / 168000.0f) < 1e-7f);
    // an sRGB texture: the mean is of the linear values, the same from the workers and from one thread
    const std::uint64_t srgb = renderer.create_texture("mean-srgb", kW, kH, rn::TextureFormat::RGBA8, false, false);
    std::vector<rn::Color32> half(static_cast<std::size_t>(kW) * kH, rn::Color32{0, 0, 0, 255});
    for (std::size_t i = 0; i < half.size(); i += 2) half[i] = rn::Color32{188, 128, 255, 255};
    JAGE_CHECK(renderer.runtime_texture(srgb)->set_pixels32(half) && renderer.apply_texture(srgb));
    const rn::TextureMean shared = renderer.textures().mean(renderer.texture_index(srgb));
    const float want[3] = {jage::assets::srgb_to_linear(188.0f / 255.0f) * 0.5f, jage::assets::srgb_to_linear(128.0f / 255.0f) * 0.5f, 0.5f};
    JAGE_CHECK(std::abs(shared.rgba[0] - want[0]) < 1e-6f && std::abs(shared.rgba[1] - want[1]) < 1e-6f && std::abs(shared.rgba[2] - want[2]) < 1e-6f && shared.rgba[3] == 1.0f);
    // one tile at a time on this thread gives the same bits
    for (std::uint32_t ty = 0; ty < kH; ty += 64) for (std::uint32_t tx = 0; tx < kW; tx += 64) JAGE_CHECK(renderer.apply_texture(srgb, rn::TextureRect{tx, ty, 64, 64}));
    const rn::TextureMean alone = renderer.textures().mean(renderer.texture_index(srgb));
    JAGE_CHECK(std::memcmp(alone.rgba, shared.rgba, sizeof alone.rgba) == 0);
}

JAGE_TEST(runtime, an_overwritten_coast_map_stays_whole_for_the_camera_still_reading_it) {
    namespace r = jage::rhi;
    auto native = jage::test::try_create_native_device("jage-coast-map", true);
    if (!jage::test::require_graphics_device(native, "runtime texture updates")) return;
    if (native->capabilities().backend != r::Backend::Metal) return;
    struct Probe final : r::testing::ForwardingDevice {
        std::uint64_t ordered = 0;
        bool reading = false;
        std::uint64_t completed_value(r::QueueType q) const noexcept override {
            return reading && q == r::QueueType::Graphics ? 0 : ForwardingDevice::completed_value(q);
        }
        r::Capabilities caps;
        Probe(std::unique_ptr<r::Device> d, r::Capabilities c) : ForwardingDevice(std::move(d), "coast"), caps(std::move(c)) {}
        const r::Capabilities& capabilities() const noexcept override { return caps; }
        void queue_wait(r::QueueType a, r::QueueType b, std::uint64_t value) override {
            if (a == r::QueueType::Graphics && b == a) ordered = std::max(ordered, value);
            ForwardingDevice::queue_wait(a, b, value);
        }
    };
    const auto caps = native->capabilities();
    Probe dev(std::move(native), caps);
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    jage::ecs::World world;
    rn::CameraTargetScene scene;
    if (!rn::build_camera_target_scene(renderer, world, scene, error)) { JAGE_CHECK(false); return; }
    constexpr std::uint32_t width = 1600, height = 900, side = 64;
    const auto old_view = renderer.create_render_texture("old-coast", width, height);
    const auto new_view = renderer.create_render_texture("new-coast", width, height);
    const std::uint64_t ids[] = {renderer.create_texture("near-coast", side, side, rn::TextureFormat::RG8, true, false),
                                 renderer.create_texture("far-coast", side, side, rn::TextureFormat::RG8, true, false),
                                 renderer.create_texture("depth", side, side, rn::TextureFormat::R8, true, false)};
    const auto paint = [&](std::uint8_t channel) {
        const std::vector<rn::Color32> map(side * side, rn::Color32{channel, channel, 0, 255});
        for (const auto id : ids) {
            if (!renderer.runtime_texture(id)->set_pixels32(map) || !renderer.apply_texture(id)) return false;
        }
        return true;
    };
    rn::MaterialAsset asset;
    asset.shader = "Unlit";
    asset.surface.surface = rn::SurfaceType::Transparent;
    asset.surface.blend = rn::BlendMode::Alpha;
    asset.textures["_BaseMap"] = rn::Renderer::texture_reference(ids[0]);
    const auto material = renderer.create_material("coast", rn::RuntimeMaterial(asset));
    world.get<rn::MeshRenderer>(scene.screen)->material.id = material;
    world.get<jage::scene::Transform>(scene.screen)->scale = {10, 10, 10};
    const auto pose = *world.get<jage::scene::Transform>(scene.screen);
    const auto mesh = *world.get<rn::MeshRenderer>(scene.screen);
    std::vector<jage::ecs::Entity> planes{scene.screen};
    for (int i = 0; i < 12; ++i) {
        const auto quad = world.create<jage::scene::Transform, rn::MeshRenderer>();
        *world.get<jage::scene::Transform>(quad) = pose;
        *world.get<rn::MeshRenderer>(quad) = mesh;
        planes.push_back(quad);
    }
    const auto move = [&](float x, std::uint64_t target) {
        constexpr float z = 71101.1f;
        world.get<rn::Camera>(scene.main_camera)->target_texture.id = target;
        world.get<jage::scene::Transform>(scene.main_camera)->position = {x, 1.5f, z + 3.2f};
        for (const auto e : planes) world.get<jage::scene::Transform>(e)->position = {x, 1.5f, z};
        world.advance_tick();
    };
    const auto settings = rn::test_scene_settings();
    const auto check = [&](std::uint64_t target, std::uint8_t expected) {
        jage::assets::Image img;
        if (!renderer.read_render_texture(target, img)) { JAGE_CHECK(false); return; }
        const auto* rgba = reinterpret_cast<const float*>(img.pixels.data());
        std::size_t changed = 0;
        for (std::size_t i = 0; i < width * height; ++i) if (!near(rgba[i * 4 + 1], expected / 255.0f, 0.01f)) ++changed;
        std::printf("    coast level %u, %zu pixels of the wrong frame\n", static_cast<unsigned>(expected), changed);
        JAGE_CHECK(changed == 0);
    };
    constexpr float port = -46173.0f;
    move(port + 400561.0f, old_view);
    JAGE_CHECK(paint(32));
    dev.begin_frame();
    JAGE_CHECK(renderer.render_camera(world, scene.main_camera, settings));
    dev.end_frame();
    const auto read = dev.submitted_value(r::QueueType::Graphics);
    move(port, new_view);
    dev.begin_frame();
    dev.reading = true;
    JAGE_CHECK(paint(192));
    renderer.submit_texture_uploads();
    dev.reading = false;
    JAGE_CHECK(dev.ordered >= read && read != 0);
    JAGE_CHECK(renderer.render_camera(world, scene.main_camera, settings));
    dev.end_frame();
    check(old_view, 32);
    check(new_view, 192);
}

// Metal compiles its text when a shader object is made: the start's are made on several workers, and the creates in order take them.
JAGE_TEST(runtime, a_starts_shader_objects_are_made_on_several_workers) {
    namespace r = jage::rhi;
    auto native = jage::test::try_create_native_device("jage-shaders-ahead", true);
    if (!jage::test::require_graphics_device(native, "the start's shader objects")) return;
    if (native->capabilities().backend != r::Backend::Metal) return jage::test::skip("only Metal makes its shader objects ahead");
    struct Probe final : r::testing::ForwardingDevice {
        r::Capabilities caps;
        const std::thread::id starter = std::this_thread::get_id();
        std::mutex mutex;
        std::set<std::thread::id> makers;
        std::set<std::uint64_t> kept;
        std::map<std::uint64_t, std::string> asked;
        Probe(std::unique_ptr<r::Device> d, r::Capabilities c) : ForwardingDevice(std::move(d), "shaders-ahead"), caps(std::move(c)) {}
        const r::Capabilities& capabilities() const noexcept override { return caps; }
        std::unique_ptr<r::ShaderObject> create_shader(const r::ShaderDesc& d) override {
            if (std::this_thread::get_id() == starter) asked.emplace(d.code_hash, d.name);
            return ForwardingDevice::create_shader(d);
        }
        // the starting thread makes some of them itself while it waits for the workers
        void keep_ahead(const r::ShaderDesc& d, std::unique_ptr<r::ShaderObject> shader) override {
            {
                const std::lock_guard lock(mutex);
                makers.insert(std::this_thread::get_id());
                kept.insert(d.code_hash);
            }
            ForwardingDevice::keep_ahead(d, std::move(shader));
        }
    };
    const auto caps = native->capabilities();
    Probe dev(std::move(native), caps);
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    std::size_t missed = 0;
    for (const auto& [code, name] : dev.asked) {
        if (dev.kept.contains(code)) continue;
        ++missed;
        std::printf("    not on the list of the start: %s\n", name.c_str());
    }
    std::printf("    %zu shader objects of the start on %zu threads, %zu of the %zu it asked for not among them\n", dev.kept.size(), dev.makers.size(), missed, dev.asked.size());
    JAGE_CHECK(!dev.asked.empty() && missed == 0);
    JAGE_CHECK(jage::jobs::worker_count() < 3 || dev.makers.size() > 1);
    dev.wait_idle();
}

// An upload whose submit the device refused, or whose device was lost before its copy completed, is done and failed; the ones around it are not.
JAGE_TEST(runtime, an_upload_the_device_refused_or_lost_is_done_and_failed) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(native, "runtime renderer")) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    FailingUploadsDevice dev(std::move(native), caps);
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t id = renderer.create_texture("refused", 32, 32, rn::TextureFormat::RGBA8, true, false);
    const std::vector<rn::Color32> block(4 * 4, rn::Color32{1, 2, 3, 255});
    const auto apply = [&] {
        JAGE_CHECK(renderer.runtime_texture(id)->set_pixels32(0, 0, 4, 4, block) && renderer.apply_texture(id));
        return renderer.texture_uploads_requested();
    };
    const auto settle = [&] { renderer.submit_texture_uploads(); dev.wait_idle(); renderer.submit_texture_uploads(); };
    settle();
    const std::uint64_t made = renderer.texture_uploads_requested();
    JAGE_CHECK(renderer.texture_uploads_done(made) && !renderer.texture_upload_failed(made));
    const std::uint64_t refused = apply();
    dev.refuse = true;
    renderer.submit_texture_uploads();
    dev.refuse = false;
    JAGE_CHECK(!renderer.texture_uploads_done(refused));
    settle();
    JAGE_CHECK(renderer.texture_uploads_done(refused) && renderer.texture_upload_failed(refused) && !renderer.texture_upload_failed(made));
    const std::uint64_t fine = apply();
    settle();
    JAGE_CHECK(fine == refused + 1 && renderer.texture_uploads_done(fine) && !renderer.texture_upload_failed(fine) && renderer.texture_upload_failed(refused));
    const std::uint64_t lost = apply();
    dev.lost = true;
    renderer.submit_texture_uploads();
    JAGE_CHECK(renderer.texture_uploads_done(lost) && renderer.texture_upload_failed(lost) && !renderer.texture_upload_failed(fine));
    dev.lost = false;
    dev.wait_idle();
}

JAGE_TEST(runtime, cameras_render_in_flight_without_a_cpu_wait_and_match_the_waited_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    // a target camera, a lower screen camera on the right half and the frame camera on the left half
    world.get<rn::Camera>(cs.main_camera)->viewport = {0, 0, 0.5f, 1};
    const jage::ecs::Entity right = spawn(world, {0, 1.5f, 3.2f}, {}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* rc = world.get<rn::Camera>(right);
    rc->viewport = {0.5f, 0, 0.5f, 1}; rc->priority = -1; rc->layers = 1; rc->clear_flags = rn::CameraClearFlags::SolidColor; rc->clear_color = {0, 0.3f, 0, 1};
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<float> waited;
    JAGE_CHECK(renderer.render_to_float(world, settings, waited, error) && renderer.stats().cameras == 3);
    // three frames back to back, each in a device frame of its own, and one wait after the last
    jage::rhi::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    jage::rendergraph::Graph graph(*dev);
    for (int f = 0; f < 3; ++f) {
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, f == 0 ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, jage::rhi::ResourceState::CopySource);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
    }
    JAGE_CHECK(renderer.stats().cameras == 3);
    dev->wait_idle();
    const std::uint32_t pitch = jage::rhi::texture_copy_pitch(settings.width * 8);
    jage::rhi::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * settings.height;
    rb.memory = jage::rhi::MemoryKind::Readback;
    rb.usage = jage::rhi::BufferUsage::CopyDest;
    const jage::rhi::BufferHandle readback = dev->create_buffer(rb);
    jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "readback");
    cl->begin();
    cl->copy_texture_to_buffer(target, jage::rhi::TextureRegion{}, readback, 0, pitch);
    cl->end();
    jage::rhi::CommandList* lists[] = {cl};
    dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
    const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
    std::size_t differ = 0;
    for (std::uint32_t y = 0; y < settings.height && bytes != nullptr; ++y) {
        const auto* row = reinterpret_cast<const std::uint16_t*>(bytes + static_cast<std::size_t>(y) * pitch);
        for (std::uint32_t i = 0; i < settings.width * 4; ++i) if (half_to_float(row[i]) != waited[static_cast<std::size_t>(y) * settings.width * 4 + i]) ++differ;
    }
    dev->unmap(readback);
    JAGE_CHECK(bytes != nullptr && differ == 0);
    if (differ != 0) std::printf("    %zu channels differ from the waited frame\n", differ);
    graph.release();
    dev->destroy_command_list(cl);
    dev->destroy(readback);
    dev->destroy(target);
    jage::jobs::stop();
}

// render_frame: a plain frame hands back the frame camera's final colour without the present copy; split cameras compose into a texture of its own.
JAGE_TEST(runtime, render_frame_hands_back_the_final_colour_without_a_copy_and_composes_split_cameras) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    jage::rhi::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    const std::uint32_t pitch = jage::rhi::texture_copy_pitch(settings.width * 8);
    jage::rhi::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * settings.height;
    rb.memory = jage::rhi::MemoryKind::Readback;
    rb.usage = jage::rhi::BufferUsage::CopyDest;
    const jage::rhi::BufferHandle readback = dev->create_buffer(rb);
    jage::rendergraph::Graph graph(*dev);
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    // one frame through render_frame, the answer copied out by the test's own pass; the frame's pass names and its channels unlike render_to_float's
    auto frame = [&](std::vector<std::string>& passes, std::string& answer) {
        std::vector<float> waited;
        if (!renderer.render_to_float(world, settings, waited, error)) return std::size_t{1};
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId out = graph.import_texture(target, state, "target");
        const jage::rendergraph::TextureId id = renderer.render_frame(world, graph, settings);
        if (!id.valid()) { dev->end_frame(); return std::size_t{1}; }
        jage::rendergraph::PassDesc p;
        p.name = "test-copy";
        p.queue = jage::rhi::QueueType::Copy;
        p.reads = {jage::rendergraph::ResourceUse{id, jage::rendergraph::Access::CopySource}};
        p.writes = {jage::rendergraph::ResourceUse{out, jage::rendergraph::Access::CopyDest}};
        p.side_effects = true;
        p.execute = [id, out](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture(ctx.texture(id), jage::rhi::TextureRegion{}, ctx.texture(out), jage::rhi::TextureRegion{}); };
        (void)graph.add_pass(std::move(p));
        graph.export_resource(out, jage::rhi::ResourceState::CopySource);
        state = jage::rhi::ResourceState::CopySource;
        if (!graph.compile()) { dev->end_frame(); return std::size_t{1}; }
        graph.execute();
        dev->end_frame();
        passes.clear();
        for (const jage::rendergraph::PassStats& ps : graph.frame_data().passes) if (!ps.culled) passes.push_back(ps.name);
        for (const jage::rendergraph::ResourceStats& rs : graph.frame_data().resources) if (rs.name == "frame-composed") answer = rs.name;
        dev->wait_idle();
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "readback");
        cl->begin();
        cl->copy_texture_to_buffer(target, jage::rhi::TextureRegion{}, readback, 0, pitch);
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
        std::size_t differ = bytes == nullptr ? 1u : 0u;
        for (std::uint32_t y = 0; y < settings.height && bytes != nullptr; ++y) {
            const auto* row = reinterpret_cast<const std::uint16_t*>(bytes + static_cast<std::size_t>(y) * pitch);
            for (std::uint32_t i = 0; i < settings.width * 4; ++i) if (half_to_float(row[i]) != waited[static_cast<std::size_t>(y) * settings.width * 4 + i]) ++differ;
        }
        dev->unmap(readback);
        return differ;
    };
    auto has = [](const std::vector<std::string>& v, std::string_view n) { return std::find(v.begin(), v.end(), n) != v.end(); };
    std::vector<std::string> passes;
    std::string composed;
    JAGE_CHECK(frame(passes, composed) == 0);
    JAGE_CHECK(!has(passes, "present-copy") && composed.empty() && !passes.empty());
    // the frame camera on the left half over a lower screen camera: composed, each camera copied into its rect
    world.get<rn::Camera>(cs.main_camera)->viewport = {0, 0, 0.5f, 1};
    const jage::ecs::Entity right = spawn(world, {0, 1.5f, 3.2f}, {}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* rc = world.get<rn::Camera>(right);
    rc->viewport = {0.5f, 0, 0.5f, 1}; rc->priority = -1; rc->layers = 1; rc->clear_flags = rn::CameraClearFlags::SolidColor; rc->clear_color = {0, 0.3f, 0, 1};
    world.advance_tick();
    JAGE_CHECK(frame(passes, composed) == 0);
    JAGE_CHECK(has(passes, "present-copy") && has(passes, "camera-clear-copy") && composed == "frame-composed");
    graph.release();
    dev->destroy(readback);
    dev->destroy(target);
    jage::jobs::stop();
}

// Render scale: the frame camera's targets at the scale, the rect's aspect and LOD kept, upscaled into a caller's target or handed back scaled.
JAGE_TEST(runtime, a_scaled_frame_renders_its_targets_at_the_scale_and_upscales_into_the_target) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    rn::RenderSettings full = rn::test_scene_settings();
    rn::RenderSettings half = full;
    half.render_scale = 0.5f;
    std::vector<float> a, b, c;
    JAGE_CHECK(renderer.render_to_float(world, full, a, error) && renderer.render_to_float(world, half, b, error));
    half.render_scale_filter = rn::RenderScaleFilter::Bilinear;
    JAGE_CHECK(renderer.render_to_float(world, half, c, error));
    JAGE_CHECK(a.size() == b.size() && b.size() == c.size() && !a.empty());
    // the same picture, softer: the mean difference per channel small, the filters apart
    double ab = 0, bc = 0;
    for (std::size_t i = 0; i < a.size(); ++i) { ab += std::abs(static_cast<double>(a[i]) - static_cast<double>(b[i])); bc += std::abs(static_cast<double>(b[i]) - static_cast<double>(c[i])); }
    ab /= static_cast<double>(a.size());
    bc /= static_cast<double>(a.size());
    std::printf("    mean channel difference: full against half %.5f, bicubic against bilinear %.5f\n", ab, bc);
    JAGE_CHECK(ab < 0.02 && bc > 0.0);
    // an odd size: the projection keeps the rect's aspect, not the rounded scaled size's
    rn::RenderSettings odd = half;
    odd.width = 321;
    odd.height = 181;
    std::vector<float> odd_pixels;
    JAGE_CHECK(renderer.render_to_float(world, odd, odd_pixels, error));
    const jage::scene::Mat4& proj = renderer.frame_projection();
    const double aspect = std::abs(static_cast<double>(proj.m[5]) / static_cast<double>(proj.m[0]));
    JAGE_CHECK(std::abs(aspect - 321.0 / 181.0) < 1e-4 && std::abs(aspect - 161.0 / 91.0) > 1e-3);
    // handed back: the scene texture at the scale; into a render target: one upscale pass, no copy
    half.render_scale_filter = rn::RenderScaleFilter::Bicubic;
    jage::rendergraph::Graph graph(*dev);
    dev->begin_frame();
    graph.begin();
    const jage::rendergraph::TextureId frame = renderer.render_frame(world, graph, half);
    const jage::rhi::TextureDesc fd = graph.texture_desc(frame);
    JAGE_CHECK(fd.width == (full.width + 1) / 2 && fd.height == (full.height + 1) / 2);
    JAGE_CHECK(graph.compile());
    graph.execute();
    dev->end_frame();
    dev->begin_frame();
    jage::rhi::TextureDesc td;
    td.width = full.width; td.height = full.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    graph.begin();
    const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "target");
    renderer.render(world, graph, id, half);
    graph.export_resource(id, jage::rhi::ResourceState::CopySource);
    JAGE_CHECK(graph.compile());
    graph.execute();
    dev->end_frame();
    std::vector<std::string> passes;
    for (const jage::rendergraph::PassStats& ps : graph.frame_data().passes) if (!ps.culled) passes.push_back(ps.name);
    JAGE_CHECK(std::find(passes.begin(), passes.end(), "frame-upscale") != passes.end() && std::find(passes.begin(), passes.end(), "present-copy") == passes.end());
    dev->wait_idle();
    graph.release();
    dev->destroy(target);
    jage::jobs::stop();
}

// Smooth metal in the sun without post-processing, as the Scene view draws it: the bicubic upscale leaves no dark pixel in the highlight.
JAGE_TEST(runtime, a_scaled_frame_keeps_the_suns_highlight_on_smooth_metal_white) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::GpuMaterial metal;
        metal.sampler = renderer.textures().sampler();
        metal.metallic = 1; metal.smoothness = 0.95f;
        renderer.bind_mesh(0x7AB0001, renderer.meshes().add_primitive("runtime/metal-ball", rn::make_sphere(0.5f, 96, 48)));
        renderer.bind_material(0x7AB0002, renderer.materials().add("runtime/smooth-metal", metal, "Lit", false, false));
        rn::MeshRenderer* ball = world.get<rn::MeshRenderer>(spawn(world, {}, {}, jage::ecs::type_id<rn::MeshRenderer>()));
        ball->mesh.id = 0x7AB0001; ball->material.id = 0x7AB0002;
        rn::Light* sun = world.get<rn::Light>(spawn(world, {}, rn::quat_from_euler_degrees(-50, 30, 0), jage::ecs::type_id<rn::Light>()));
        sun->kind = rn::LightKind::Directional; sun->intensity = 100000; sun->shadows = false;
        rn::Environment* sky = world.get<rn::Environment>(spawn(world, {}, {}, jage::ecs::type_id<rn::Environment>()));
        sky->ambient_mode = rn::AmbientMode::Flat; sky->ambient_sky_color = {0.4f, 0.4f, 0.4f, 1};
        const jage::ecs::Entity eye = spawn(world, {0, 0, 2.5f}, {}, jage::ecs::type_id<rn::Camera>());
        rn::Camera* camera = world.get<rn::Camera>(eye);
        camera->fov = 30; camera->msaa = 1; camera->main = true; camera->post_processing = false;
        camera->exposure_mode = rn::ExposureMode::Fixed; camera->ev100 = 15;
        camera->clear_flags = rn::CameraClearFlags::SolidColor; camera->clear_color = {0.2f, 0.3f, 0.4f, 1};
        world.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 480; s.height = 360; s.msaa = 1; s.aa_method = rn::AaMethod::None; s.shadows = false;
        std::vector<float> soft, sharp, post;
        for (const float scale : {0.5f, 0.75f, 0.67f}) {
            s.render_scale = scale;
            s.render_scale_filter = rn::RenderScaleFilter::Bilinear;
            JAGE_CHECK(renderer.render_to_float(world, s, soft, error));
            s.render_scale_filter = rn::RenderScaleFilter::Bicubic;
            JAGE_CHECK(renderer.render_to_float(world, s, sharp, error));
            JAGE_CHECK(soft.size() == sharp.size() && soft.size() == std::size_t{480} * 360 * 4);
            std::size_t white = 0, dark = 0, endless = 0;
            float brightest = 0, least = 1e30f;
            for (std::size_t i = 0; i < std::min(soft.size(), sharp.size()); ++i) {
                if ((i & 3u) == 3u) continue;
                if (!(sharp[i] < 65505)) ++endless;
                brightest = std::max(brightest, soft[i]);
                if (!(soft[i] >= 1)) continue;
                ++white; least = std::min(least, sharp[i]);
                if (!(sharp[i] >= 0.5f)) ++dark;
            }
            std::printf("    scale %.2f: brightest %.0f, %zu channels past white, the darkest of them %.3f, %zu dark, %zu not finite\n",
                        static_cast<double>(scale), static_cast<double>(brightest), white, static_cast<double>(least), dark, endless);
            JAGE_CHECK(brightest > 1000 && white >= 24);
            JAGE_CHECK(dark == 0 && endless == 0);
        }
        // the same frame with post-processing is at most white before the upscale; its picture's sum tells two builds apart
        world.get<rn::Camera>(eye)->post_processing = true;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, post, error));
        std::uint64_t sum = 14695981039346656037ull;
        float most = 0;
        for (const float v : post) { sum = (sum ^ std::bit_cast<std::uint32_t>(v)) * 1099511628211ull; most = std::max(most, v); }
        std::printf("    with post-processing at most %.3f, sum %016llx\n", static_cast<double>(most), static_cast<unsigned long long>(sum));
        JAGE_CHECK(!post.empty() && most <= 1);
    }
    jage::jobs::stop();
}

// The bicubic upscale is the plain Catmull-Rom filter up to white, its ringing included; no outer read of a brighter texel counts above white.
JAGE_TEST(runtime, the_bicubic_upscale_limits_only_what_is_brighter_than_white) {
    namespace r = jage::rhi;
    namespace rg = jage::rendergraph;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    static constexpr std::uint32_t kW = 16, kH = 12, kOutW = 24, kOutH = 18;
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        auto* program = renderer.fullscreen_program("present.slang", "fsUpscaleBicubic", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
        JAGE_CHECK(program != nullptr);
        const auto upscaled = [&](const std::vector<float>& texels) {
            std::vector<float> pixels;
            if (program == nullptr) return pixels;
            std::vector<std::uint16_t> half;
            for (const float v : texels) half.push_back(jage::assets::half_from_float(v));
            r::TextureDesc td;
            td.width = kW; td.height = kH; td.format = r::Format::RGBA16Float;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.upload_state = r::ResourceState::ShaderRead;
            const r::TextureHandle source = dev->create_texture(td, {reinterpret_cast<const std::uint8_t*>(half.data()), half.size() * 2});
            td.width = kOutW; td.height = kOutH;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
            const r::TextureHandle target = dev->create_texture(td);
            const std::uint32_t pitch = r::texture_copy_pitch(kOutW * 8);
            r::BufferDesc rb;
            rb.size = static_cast<std::uint64_t>(pitch) * kOutH; rb.memory = r::MemoryKind::Readback; rb.usage = r::BufferUsage::CopyDest;
            const r::BufferHandle readback = dev->create_buffer(rb);
            rg::Graph graph(*dev);
            dev->begin_frame();
            graph.begin();
            const rg::TextureId in = graph.import_texture(source, r::ResourceState::ShaderRead, "upscale-in"), out = graph.import_texture(target, r::ResourceState::Common, "upscale-out");
            renderer.add_fullscreen_pass(graph, "test-upscale", program, {in}, out, kOutW, kOutH, [](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
                const std::uint32_t p[] = {idx[0], sampler, std::bit_cast<std::uint32_t>(static_cast<float>(kW)), std::bit_cast<std::uint32_t>(static_cast<float>(kH))};
                std::memcpy(push, p, sizeof p);
                return sizeof p;
            });
            graph.export_resource(out, r::ResourceState::CopySource);
            JAGE_CHECK(graph.compile());
            graph.execute();
            dev->end_frame();
            dev->wait_idle();
            r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "upscale readback");
            cl->begin();
            cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
            cl->end();
            r::CommandList* lists[] = {cl};
            dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
            dev->destroy_command_list(cl);
            const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
            JAGE_CHECK(bytes != nullptr);
            for (std::uint32_t i = 0; i < kOutW * kOutH * 4 && bytes != nullptr; ++i) {
                std::uint16_t h = 0;
                std::memcpy(&h, bytes + static_cast<std::size_t>(i / (kOutW * 4)) * pitch + static_cast<std::size_t>(i % (kOutW * 4)) * 2, 2);
                pixels.push_back(half_to_float(h));
            }
            dev->unmap(readback);
            graph.release();
            dev->destroy(readback); dev->destroy(target); dev->destroy(source);
            return pixels;
        };
        // up to white: every pixel as the filter without a limit gives it, computed here
        std::vector<float> texels(std::size_t{kW} * kH * 4, 1.0f);
        std::uint32_t seed = 7;
        for (std::size_t i = 0; i < texels.size(); ++i) if ((i & 3u) != 3u) { seed = seed * 1664525u + 1013904223u; texels[i] = static_cast<float>(seed >> 24) / 255.0f; }
        const auto bilinear = [&](double x, double y, std::uint32_t c) {
            const double fx = std::floor(x - 0.5), fy = std::floor(y - 0.5), ax = x - 0.5 - fx, ay = y - 0.5 - fy;
            const auto at = [&](double tx, double ty) { return static_cast<double>(texels[(static_cast<std::size_t>(std::clamp(ty, 0.0, kH - 1.0)) * kW + static_cast<std::size_t>(std::clamp(tx, 0.0, kW - 1.0))) * 4 + c]); };
            return (at(fx, fy) * (1 - ax) + at(fx + 1, fy) * ax) * (1 - ay) + (at(fx, fy + 1) * (1 - ax) + at(fx + 1, fy + 1) * ax) * ay;
        };
        std::vector<float> plain = upscaled(texels);
        JAGE_CHECK(plain.size() == std::size_t{kOutW} * kOutH * 4);
        double apart = 0, over = 0;
        for (std::uint32_t y = 0; y < kOutH; ++y) for (std::uint32_t x = 0; x < kOutW; ++x) for (std::uint32_t c = 0; c < 3; ++c) {
            struct Axis { double before, after, middle, w0, w12, w3; };
            const auto axis = [](double pos) {
                const double centre = std::floor(pos - 0.5) + 0.5, f = pos - centre, f2 = f * f, f3 = f2 * f;
                const double w1 = 1.5 * f3 - 2.5 * f2 + 1, w2 = -1.5 * f3 + 2 * f2 + 0.5 * f;
                return Axis{centre - 1, centre + 2, centre + w2 / (w1 + w2), -0.5 * f3 + f2 - 0.5 * f, w1 + w2, 0.5 * f3 - 0.5 * f2};
            };
            const Axis h = axis((x + 0.5) * kW / kOutW), v = axis((y + 0.5) * kH / kOutH);
            const double sum = bilinear(h.middle, v.before, c) * h.w12 * v.w0 + bilinear(h.before, v.middle, c) * h.w0 * v.w12 + bilinear(h.middle, v.middle, c) * h.w12 * v.w12
                             + bilinear(h.after, v.middle, c) * h.w3 * v.w12 + bilinear(h.middle, v.after, c) * h.w12 * v.w3;
            const double expected = std::max(0.0, sum / (h.w12 * v.w0 + h.w0 * v.w12 + h.w12 * v.w12 + h.w3 * v.w12 + h.w12 * v.w3));
            const double got = plain.empty() ? -1 : static_cast<double>(plain[(static_cast<std::size_t>(y) * kOutW + x) * 4 + c]);
            apart = std::max(apart, std::fabs(got - expected));
            over = std::max(over, got);
        }
        // one texel past white in an even ground: no pixel around it falls below what a white texel leaves
        for (std::size_t i = 0; i < texels.size(); ++i) if ((i & 3u) != 3u) texels[i] = 0.3f;
        for (std::uint32_t c = 0; c < 3; ++c) texels[(std::size_t{6} * kW + 8) * 4 + c] = 65504.0f;
        const std::vector<float> spot = upscaled(texels);
        double least = 1, alpha = 0;
        std::size_t endless = 0;
        for (std::size_t i = 0; i < spot.size(); ++i) {
            const double v = static_cast<double>(spot[i]);
            if ((i & 3u) == 3u) alpha = std::max(alpha, std::fabs(v - 1));
            else if (!(v < 65505)) ++endless;
            else least = std::min(least, v);
        }
        std::printf("    up to white: at most %.4f from the filter, brightest %.3f; beside 65504 at least %.3f, %zu not finite\n", apart, over, least, endless);
        JAGE_CHECK(apart < 0.012 && over > 1.02);
        JAGE_CHECK(least > 0.2 && endless == 0 && alpha < 0.002);
    }
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_resized_render_texture_reaches_the_asset_material_that_samples_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    // the quad samples the target through an asset material naming it by its asset path, as bind_project_assets binds one
    const std::string path = "textures/minimap.rendertexture.json";
    JAGE_CHECK(renderer.alias_render_texture(cs.render_texture, path));
    rn::MaterialAsset asset;
    asset.shader = "Unlit";
    asset.surface.base_map_st = {0.25f, 0.25f, 0, 0.75f};
    asset.textures["_BaseMap"] = path;
    const rn::MaterialTextureLoader load = [](const std::string&, jage::assets::Image&) { return false; };
    const rn::MaterialTextureImportLoader load_import = [&](const std::string& reference, rn::MaterialTextureImport& out) { out.sampler = renderer.textures().sampler_settings(reference); return true; };
    std::vector<std::string> issues;
    constexpr std::uint64_t kAsset = 7100;
    renderer.bind_material(kAsset, rn::add_material_asset(renderer.materials(), renderer.textures(), "asset/screen", asset, load, issues, {}, load_import));
    renderer.bind_material_asset(kAsset, "asset/screen", asset);
    world.get<rn::MeshRenderer>(cs.screen)->material.id = kAsset;
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(issues.empty() && renderer.render_to_image(world, settings, before, error));
    JAGE_CHECK(against_reference("render-texture", dev->capabilities().backend, before) == 0);
    const std::uint32_t old_index = renderer.textures().find(path);
    // twice the size: a new texture, its alias moved to it and the asset material recorded again
    JAGE_CHECK(renderer.bind_render_texture(cs.render_texture, 128, 128));
    JAGE_CHECK(renderer.render_to_image(world, settings, after, error));
    const std::uint32_t index = renderer.textures().find(rn::Renderer::texture_reference(cs.render_texture));
    // the record names the texture, on texture slots by its alias in the material's window
    JAGE_CHECK(index != 0 && renderer.textures().find(path) == index && renderer.materials().window_registry()->source(renderer.materials().record(renderer.bound_material(kAsset))->base_map) == index);
    JAGE_CHECK(old_index != 0 && renderer.textures().size(path)[0] == 128);
    // the quad still shows the cube: the centre within a few levels of the 64-texel frame's
    const std::uint8_t* a = pixel(before, settings.width, settings.width / 2, settings.height / 2);
    const std::uint8_t* b = pixel(after, settings.width, settings.width / 2, settings.height / 2);
    JAGE_CHECK(std::abs(a[0] - b[0]) <= 24 && std::abs(a[1] - b[1]) <= 24 && std::abs(a[2] - b[2]) <= 24 && b[0] > b[2]);
    jage::jobs::stop();
}

// A UI panel's render texture (premultiplied) on a world quad in alpha mode shows as the same panel from a straight texture: the
// material reads its base map straight (one blending premultiplied reads it as it is), and follows the texture when a script swaps it
JAGE_TEST(runtime, a_material_in_alpha_mode_shows_a_premultiplied_panel_as_its_straight_twin_and_follows_the_texture) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::CameraTargetScene cs;
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
        constexpr std::uint32_t kW = 64, kH = 32;
        // the panel: a half-transparent fill over a transparent clear, drawn by the UI into a render texture
        const std::uint64_t panel = renderer.create_render_texture("ui-panel", kW, kH);
        jage::ui::CanvasRenderer canvas(*dev, jage::rhi::Format::RGBA16Float);
        const rn::Renderer::RenderTarget target = renderer.render_texture_target(panel);
        JAGE_CHECK(panel != 0 && canvas.valid() && target.texture.valid());
        if (!target.texture.valid() || !canvas.valid()) return;
        jage::ui::DrawList list;
        list.rect(jage::ui::Rect{0, 0, static_cast<float>(kW), static_cast<float>(kH)}, jage::ui::Color::rgba(230 / 255.0f, 200 / 255.0f, 40 / 255.0f, 0.5f));
        const jage::ui::Color none = jage::ui::Color::transparent();
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "test-ui-panel");
        cl->begin();
        canvas.begin_frame();
        JAGE_CHECK(canvas.render_linear(list, *cl, target.texture, *target.state, kW, kH, &none));
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        // its straight twin: the fill's sRGB bytes and alpha
        const std::uint64_t twin = renderer.create_texture("ui-panel-straight", kW, kH, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(renderer.runtime_texture(twin)->set_pixels(std::vector<sc::Color>(static_cast<std::size_t>(kW) * kH, sc::Color{230 / 255.0f, 200 / 255.0f, 40 / 255.0f, 0.5f})) && renderer.apply_texture(twin));
        rn::MaterialAsset asset;
        asset.shader = "Unlit";
        asset.surface.surface = rn::SurfaceType::Transparent;
        asset.surface.blend = rn::BlendMode::Alpha;
        asset.textures["_BaseMap"] = rn::Renderer::texture_reference(panel);
        const std::uint64_t material = renderer.create_material("panel-on-a-quad", rn::RuntimeMaterial(asset));
        world.get<rn::MeshRenderer>(cs.screen)->material.id = material;
        world.advance_tick();
        const rn::RenderSettings settings = rn::test_scene_settings();
        const auto frame = [&](const char* what, std::vector<std::uint8_t>& px) {
            JAGE_CHECK(renderer.render_to_image(world, settings, px, error));
            const rn::GpuMaterial* rec = renderer.materials().record(renderer.bound_material(material));
            const bool flagged = rec != nullptr && (rec->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) != 0;
            const std::uint8_t* c = px.empty() ? nullptr : pixel(px, settings.width, settings.width / 2, settings.height / 2);
            std::printf("    %s: centre %d %d %d, base map %s\n", what, c != nullptr ? c[0] : -1, c != nullptr ? c[1] : -1, c != nullptr ? c[2] : -1, flagged ? "premultiplied" : "straight");
            return flagged;
        };
        std::vector<std::uint8_t> from_panel, from_twin, back;
        JAGE_CHECK(frame("the panel's render texture", from_panel));
        JAGE_CHECK(renderer.runtime_material(material)->set_texture("_BaseMap", rn::Renderer::texture_reference(twin)));
        JAGE_CHECK(!frame("its straight twin", from_twin));
        JAGE_CHECK(renderer.runtime_material(material)->set_texture("_BaseMap", rn::Renderer::texture_reference(panel)));
        JAGE_CHECK(frame("the render texture again", back));
        // a material that blends premultiplied (One, OneMinusSrcAlpha) takes the texture as it is
        rn::MaterialAsset premultiply = asset;
        premultiply.surface.blend = rn::BlendMode::Premultiply;
        const std::uint64_t other = renderer.create_material("panel-premultiply", rn::RuntimeMaterial(premultiply));
        world.get<rn::MeshRenderer>(cs.screen)->material.id = other;
        world.advance_tick();
        std::vector<std::uint8_t> blended;
        JAGE_CHECK(renderer.render_to_image(world, settings, blended, error));
        const rn::GpuMaterial* prec = renderer.materials().record(renderer.bound_material(other));
        JAGE_CHECK(prec != nullptr && (prec->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) == 0);
        if (from_panel.size() != from_twin.size() || back.size() != from_twin.size() || blended.size() != from_twin.size() || from_twin.empty()) { JAGE_CHECK(false); return; }
        int worst = 0;
        for (std::uint32_t y = settings.height / 2 - 4; y <= settings.height / 2 + 4; ++y)
            for (std::uint32_t x = settings.width / 2 - 4; x <= settings.width / 2 + 4; ++x)
                for (int c = 0; c < 3; ++c) {
                    const int t = pixel(from_twin, settings.width, x, y)[c];
                    worst = std::max({worst, std::abs(pixel(from_panel, settings.width, x, y)[c] - t), std::abs(pixel(back, settings.width, x, y)[c] - t), std::abs(pixel(blended, settings.width, x, y)[c] - t)});
                }
        std::printf("    largest difference to the straight twin: %d\n", worst);
        JAGE_CHECK(worst <= 1);
        dev->wait_idle();
    }
    jage::jobs::stop();
}

// Shader graph (per sampled texture), decal materials, and materials recorded BEFORE their render texture first exists:
// a 50 percent white UI fill renders within one level of its straight twin for Unlit, Lit, Particles, ShaderGraph and Decal.
JAGE_TEST(runtime, shader_graph_decal_and_late_render_textures_read_premultiplied_straight) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::DecalSettings decal_settings;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(decal_settings));
        jage::ecs::World world;
        rn::CameraTargetScene cs;
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
        constexpr std::uint32_t kW = 64, kH = 32;
        const std::string late_alias = "late-ui-panel-50";
        // straight twin of the 50 percent white fill, plus an opaque straight tint texture sampled beside it in the shader graph
        const std::uint64_t twin_id = renderer.create_texture("late-ui-panel-straight", kW, kH, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(renderer.runtime_texture(twin_id)->set_pixels(std::vector<sc::Color>(static_cast<std::size_t>(kW) * kH, sc::Color{1.0f, 1.0f, 1.0f, 0.5f})) && renderer.apply_texture(twin_id));
        const std::string twin_ref = rn::Renderer::texture_reference(twin_id);
        const std::uint64_t tint_id = renderer.create_texture("sg-straight-tint", 4, 4, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(renderer.runtime_texture(tint_id)->set_pixels(std::vector<sc::Color>(16, sc::Color{200 / 255.0f, 160 / 255.0f, 80 / 255.0f, 1.0f})) && renderer.apply_texture(tint_id));
        const std::string tint_ref = rn::Renderer::texture_reference(tint_id);

        // 1. Build a transparent Unlit ShaderGraph sampling BOTH _PanelTex (premultiplied RT) and _TintTex (straight)
        namespace sg = jage::shadergraph;
        namespace json = jage::core::json;
        sg::Graph g = sg::new_graph("premul-test/panel", sg::TargetMaterial::Unlit);
        g.target.surface = sg::SurfaceType::Transparent;
        g.target.alpha_mode = sg::AlphaMode::Alpha;
        std::string prop_panel, prop_tint, node_panel, node_tint, samp_panel, samp_tint, mul_rgb, base_block, alpha_block;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha_block, error));
        JAGE_CHECK(sg::add_property(g, "texture2d", "PanelTex", "_PanelTex", prop_panel, error));
        JAGE_CHECK(sg::add_property(g, "texture2d", "TintTex", "_TintTex", prop_tint, error));
        json::Value sp_set(json::Object{}); sp_set.set("property", json::Value(prop_panel));
        json::Value st_set(json::Object{}); st_set.set("property", json::Value(prop_tint));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, sp_set, node_panel, error) && sg::add_node(g, "Property", 0, 0, st_set, node_tint, error));
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), samp_panel, error));
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), samp_tint, error));
        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, json::Value(json::Object{}), mul_rgb, error));
        JAGE_CHECK(sg::connect(g, node_panel, 0, samp_panel, 1, error) && sg::connect(g, node_tint, 0, samp_tint, 1, error));
        JAGE_CHECK(sg::connect(g, samp_panel, 0, mul_rgb, 0, error) && sg::connect(g, samp_tint, 0, mul_rgb, 1, error));
        JAGE_CHECK(!base_block.empty() && sg::connect(g, mul_rgb, 2, base_block, 0, error) && sg::connect(g, samp_panel, 7, alpha_block, 0, error));
        const jage::test::TempDir sg_dir_tmp_3("sg-premul-rt", false);
        const std::string& sg_dir = sg_dir_tmp_3.path();
        JAGE_CHECK(p::create_directories(sg_dir) && p::write_text(p::join(sg_dir, "panel.shadergraph"), json::write(g.to_json())));

        // 2. Record ALL FIVE material kinds BEFORE the render texture ("late-ui-panel-50") first exists
        const rn::MaterialTextureLoader none;
        auto make_surface = [&](const char* shader, const std::string& tex_key) {
            rn::MaterialAsset a;
            a.shader = shader;
            if (std::string_view(shader).starts_with("Particles")) {
                a.particle.surface = rn::SurfaceType::Transparent;
                a.particle.blend = rn::BlendMode::Alpha;
            } else {
                a.surface.surface = rn::SurfaceType::Transparent;
                a.surface.blend = rn::BlendMode::Alpha;
            }
            a.textures["_BaseMap"] = tex_key;
            return a;
        };
        std::vector<std::string> issues;
        const std::uint32_t unlit_late_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "late-unlit", make_surface("Unlit", late_alias), none, issues);
        const std::uint32_t unlit_twin_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "twin-unlit", make_surface("Unlit", twin_ref), none, issues);
        const std::uint32_t lit_late_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "late-lit", make_surface("Lit", late_alias), none, issues);
        const std::uint32_t lit_twin_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "twin-lit", make_surface("Lit", twin_ref), none, issues);
        const std::uint32_t part_late_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "late-part", make_surface("ParticlesUnlit", late_alias), none, issues);
        const std::uint32_t part_twin_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "twin-part", make_surface("ParticlesUnlit", twin_ref), none, issues);

        json::Value sg_late_mat = sg::default_material(g, "panel.shadergraph", "late");
        json::Value sg_late_tex(json::Object{}); sg_late_tex.set("_PanelTex", json::Value(late_alias)); sg_late_tex.set("_TintTex", json::Value(tint_ref));
        sg_late_mat.set("textures", std::move(sg_late_tex));
        rn::GraphMaterialLayout sg_layout;
        issues.clear();
        const std::uint32_t sg_late_idx = rn::add_graph_material(renderer.materials(), renderer.textures(), "late-sg", g, "panel.shadergraph", sg_late_mat, none, sg::GenerateOptions{}, issues, {}, &sg_layout);
        json::Value sg_twin_mat = sg::default_material(g, "panel.shadergraph", "twin");
        json::Value sg_twin_tex(json::Object{}); sg_twin_tex.set("_PanelTex", json::Value(twin_ref)); sg_twin_tex.set("_TintTex", json::Value(tint_ref));
        sg_twin_mat.set("textures", std::move(sg_twin_tex));
        issues.clear();
        const std::uint32_t sg_twin_idx = rn::add_graph_material(renderer.materials(), renderer.textures(), "twin-sg", g, "panel.shadergraph", sg_twin_mat, none, sg::GenerateOptions{}, issues);
        JAGE_CHECK(issues.empty() && sg_late_idx != 0xFFFFFFFFu && sg_twin_idx != 0xFFFFFFFFu);

        rn::MaterialAsset decal_late; decal_late.shader = "Decal"; decal_late.decal.affects_normal = false; decal_late.textures["Base_Map"] = late_alias;
        rn::MaterialAsset decal_twin; decal_twin.shader = "Decal"; decal_twin.decal.affects_normal = false; decal_twin.textures["Base_Map"] = twin_ref;
        issues.clear();
        const std::uint32_t decal_late_idx = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "late-decal", decal_late, none, issues);
        issues.clear();
        const std::uint32_t decal_twin_idx = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "twin-decal", decal_twin, none, issues);
        JAGE_CHECK(issues.empty() && decal_late_idx != 0xFFFFFFFFu && decal_twin_idx != 0xFFFFFFFFu);

        // Before the render texture exists, none of the late records have the premultiplied flag set
        JAGE_CHECK((renderer.materials().record(unlit_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) == 0);
        JAGE_CHECK((renderer.materials().record(lit_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) == 0);
        JAGE_CHECK((renderer.materials().record(part_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) == 0);
        JAGE_CHECK((renderer.decal_materials().record(decal_late_idx)->flags & rn::kDecalBaseMapPremultiplied) == 0);

        // 3. NOW create the render texture, alias it as "late-ui-panel-50", and draw a 50 percent white UI fill into it
        const std::uint64_t panel = renderer.create_render_texture("late-ui-panel-rt", kW, kH);
        JAGE_CHECK(panel != 0 && renderer.alias_render_texture(panel, late_alias));
        jage::ui::CanvasRenderer canvas(*dev, jage::rhi::Format::RGBA16Float);
        const rn::Renderer::RenderTarget target = renderer.render_texture_target(panel);
        JAGE_CHECK(canvas.valid() && target.texture.valid());
        if (!canvas.valid() || !target.texture.valid()) return;
        jage::ui::DrawList list;
        list.rect(jage::ui::Rect{0, 0, static_cast<float>(kW), static_cast<float>(kH)}, jage::ui::Color::rgba(1.0f, 1.0f, 1.0f, 0.5f));
        const jage::ui::Color none_clear = jage::ui::Color::transparent();
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "test-late-ui-panel");
        cl->begin();
        canvas.begin_frame();
        JAGE_CHECK(canvas.render_linear(list, *cl, target.texture, *target.state, kW, kH, &none_clear));
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);

        // Every late-recorded material must now carry the new texture handle and its premultiplied flag (per sampled texture in ShaderGraph)
        JAGE_CHECK((renderer.materials().record(unlit_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) != 0);
        JAGE_CHECK((renderer.materials().record(lit_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) != 0);
        JAGE_CHECK((renderer.materials().record(part_late_idx)->features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) != 0);
        JAGE_CHECK((renderer.decal_materials().record(decal_late_idx)->flags & rn::kDecalBaseMapPremultiplied) != 0);
        const std::span<const std::uint32_t> sg_words = renderer.materials().graph_block_words(sg_late_idx);
        std::uint32_t panel_flag = 99, tint_flag = 99;
        for (const rn::GraphMaterialLayout::Slot& s : sg_layout.textures) {
            if (s.reference == "_PanelTex" && s.word + 2 < sg_words.size()) panel_flag = sg_words[s.word + 2];
            if (s.reference == "_TintTex" && s.word + 2 < sg_words.size()) tint_flag = sg_words[s.word + 2];
        }
        JAGE_CHECK(panel_flag == 1u && tint_flag == 0u);

        // 4. Render pixels for Unlit, Lit, ParticlesUnlit, and ShaderGraph on the quad and compare each against its straight twin
        const rn::RenderSettings settings = rn::test_scene_settings();
        auto compare_quad = [&](const char* label, std::uint64_t id_late, std::uint32_t idx_late, std::uint64_t id_twin, std::uint32_t idx_twin) {
            renderer.bind_material(id_late, idx_late);
            renderer.bind_material(id_twin, idx_twin);
            std::vector<std::uint8_t> px_late, px_twin;
            world.get<rn::MeshRenderer>(cs.screen)->material.id = id_late;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, settings, px_late, error));
            world.get<rn::MeshRenderer>(cs.screen)->material.id = id_twin;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, settings, px_twin, error));
            int worst = 0;
            for (std::uint32_t y = settings.height / 2 - 4; y <= settings.height / 2 + 4; ++y)
                for (std::uint32_t x = settings.width / 2 - 4; x <= settings.width / 2 + 4; ++x)
                    for (int c = 0; c < 3; ++c)
                        worst = std::max(worst, std::abs(int(pixel(px_late, settings.width, x, y)[c]) - int(pixel(px_twin, settings.width, x, y)[c])));
            const std::uint8_t* cl_px = pixel(px_late, settings.width, settings.width / 2, settings.height / 2);
            const std::uint8_t* ct_px = pixel(px_twin, settings.width, settings.width / 2, settings.height / 2);
            std::printf("    %s: late %d %d %d vs twin %d %d %d (diff %d)\n", label, cl_px[0], cl_px[1], cl_px[2], ct_px[0], ct_px[1], ct_px[2], worst);
            JAGE_CHECK(worst <= 1);
        };
        compare_quad("late Unlit", 0x13840001ull, unlit_late_idx, 0x13840002ull, unlit_twin_idx);
        compare_quad("late Lit", 0x13840003ull, lit_late_idx, 0x13840004ull, lit_twin_idx);
        compare_quad("late ParticlesUnlit", 0x13840005ull, part_late_idx, 0x13840006ull, part_twin_idx);
        compare_quad("late ShaderGraph", 0x13840007ull, sg_late_idx, 0x13840008ull, sg_twin_idx);

        // Runtime swap on a ShaderGraph copy: flag follows _PanelTex (1 -> 0 -> 1) while _TintTex stays 0
        auto sg_source = std::make_shared<rn::GraphMaterialSource>();
        sg_source->assets_dir = sg_dir;
        sg_source->graph = g;
        constexpr std::uint64_t kSgAsset = 0x13840020ull;
        renderer.bind_graph_material_asset(kSgAsset, sg_source, sg_late_mat);
        const std::uint64_t sg_rt_id = renderer.create_material("rt-sg-swap", *renderer.graph_material_asset(kSgAsset));
        auto sg_panel_flags = [&](std::uint32_t& pf, std::uint32_t& tf) {
            renderer.sync_runtime_assets();
            const std::span<const std::uint32_t> words = renderer.materials().graph_block_words(renderer.bound_material(sg_rt_id));
            pf = 99; tf = 99;
            for (const rn::GraphMaterialLayout::Slot& s : sg_layout.textures) {
                if (s.reference == "_PanelTex" && s.word + 2 < words.size()) pf = words[s.word + 2];
                if (s.reference == "_TintTex" && s.word + 2 < words.size()) tf = words[s.word + 2];
            }
        };
        std::uint32_t pf = 99, tf = 99;
        sg_panel_flags(pf, tf);
        JAGE_CHECK(pf == 1u && tf == 0u);
        JAGE_CHECK(renderer.runtime_material(sg_rt_id)->set_texture("_PanelTex", twin_ref));
        sg_panel_flags(pf, tf);
        JAGE_CHECK(pf == 0u && tf == 0u);
        JAGE_CHECK(renderer.runtime_material(sg_rt_id)->set_texture("_PanelTex", late_alias));
        sg_panel_flags(pf, tf);
        JAGE_CHECK(pf == 1u && tf == 0u);

        // 5. Render pixels for Decal (projected along -z onto an opaque quad at cs.screen) and compare late premultiplied RT vs straight twin
        rn::MaterialAsset opaque_bg; opaque_bg.shader = "Lit"; opaque_bg.surface.base_color = {0.15f, 0.2f, 0.25f, 1.0f};
        const std::uint32_t bg_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "decal-bg", opaque_bg, none, issues);
        renderer.bind_material(0x13840010ull, bg_idx);
        world.get<rn::MeshRenderer>(cs.screen)->material.id = 0x13840010ull;
        world.advance_tick();
        std::vector<std::uint8_t> dec_bg_px;
        JAGE_CHECK(renderer.render_to_image(world, settings, dec_bg_px, error));
        const jage::scene::Transform screen_tf = *world.get<jage::scene::Transform>(cs.screen);
        renderer.bind_decal_material(0x13840011ull, decal_late_idx);
        renderer.bind_decal_material(0x13840012ull, decal_twin_idx);
        const jage::ecs::TypeId decal_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
        const jage::ecs::Entity proj = world.create(decal_types);
        jage::scene::Transform* ptf = world.get<jage::scene::Transform>(proj);
        ptf->position = {screen_tf.position.x, screen_tf.position.y, screen_tf.position.z + 1.0f};
        ptf->rotation = {};
        ptf->scale = {1.0f, 1.0f, 1.0f};
        rn::DecalProjector* dp = world.get<rn::DecalProjector>(proj);
        dp->size = {4.0f, 4.0f, 2.0f};
        dp->material.id = 0x13840011ull;
        world.advance_tick();
        std::vector<std::uint8_t> dec_late_px, dec_twin_px;
        JAGE_CHECK(renderer.render_to_image(world, settings, dec_late_px, error));
        dp->material.id = 0x13840012ull;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, dec_twin_px, error));
        int dec_worst = 0;
        for (std::uint32_t y = settings.height / 2 - 4; y <= settings.height / 2 + 4; ++y)
            for (std::uint32_t x = settings.width / 2 - 4; x <= settings.width / 2 + 4; ++x)
                for (int c = 0; c < 3; ++c)
                    dec_worst = std::max(dec_worst, std::abs(int(pixel(dec_late_px, settings.width, x, y)[c]) - int(pixel(dec_twin_px, settings.width, x, y)[c])));
        const std::uint8_t* bg_px = pixel(dec_bg_px, settings.width, settings.width / 2, settings.height / 2);
        const std::uint8_t* dl_px = pixel(dec_late_px, settings.width, settings.width / 2, settings.height / 2);
        const std::uint8_t* dt_px = pixel(dec_twin_px, settings.width, settings.width / 2, settings.height / 2);
        std::printf("    late Decal: bg %d %d %d -> late %d %d %d vs twin %d %d %d (diff %d)\n", bg_px[0], bg_px[1], bg_px[2], dl_px[0], dl_px[1], dl_px[2], dt_px[0], dt_px[1], dt_px[2], dec_worst);
        JAGE_CHECK(int(dl_px[0]) - int(bg_px[0]) > 20 && dec_worst <= 1);
        dev->wait_idle();
        (void)p::remove_directory(sg_dir);
    }
    jage::jobs::stop();
}

// Texture.Apply (render_bindings texture_apply): a script's texture is staged and copied by the next frame start; the environment bake of that frame, which reads it
// through a bindless index no pass declares, sees the whole copy. A presented sky (the frame override) names the texture as its panorama.
JAGE_TEST(runtime, a_texture_applied_by_a_script_is_baked_whole_into_the_ambient_probe_of_the_same_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    constexpr std::uint32_t kSize = 256;
    const std::uint64_t tex = renderer.create_texture("script-panorama", kSize, kSize, rn::TextureFormat::RGBAFloat, true, false);
    JAGE_CHECK(tex != 0);
    rn::FrameOverride& o = renderer.frame_override();
    o.active = true;
    o.sky = true;
    o.skybox.name = "script-panorama";
    o.skybox.shader = std::string(rn::kPanoramaSky);
    o.skybox.textures["panorama"] = rn::Renderer::texture_reference(tex);
    const rn::RenderSettings settings = rn::test_scene_settings();
    int wrong = 0;
    constexpr int kFrames = 24;
    for (int k = 0; k < kFrames; ++k) {
        const bool red = (k % 2) == 0;
        const std::vector<sc::Color> fill(static_cast<std::size_t>(kSize) * kSize, red ? sc::Color{4, 0, 0, 1} : sc::Color{0, 0, 4, 1});
        JAGE_CHECK(renderer.runtime_texture(tex)->set_pixels(fill) && renderer.apply_texture(tex));
        o.sky_key = static_cast<std::uint64_t>(k) + 1;  // the bake keys on it: every frame bakes
        std::vector<std::uint8_t> frame;
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        if (frame.empty()) break;
        // the probe's constant terms: the panorama's mean colour
        const auto probe = renderer.ambient_probe();
        const float r = probe[3], g = probe[7], b = probe[11];
        const bool ok = red ? (r > 0.05f && b < 0.25f * r && g < 0.25f * r) : (b > 0.05f && r < 0.25f * b && g < 0.25f * b);
        if (!ok) { ++wrong; std::printf("    frame %d: probe constant %g %g %g, wanted %s\n", k, static_cast<double>(r), static_cast<double>(g), static_cast<double>(b), red ? "red" : "blue"); }
    }
    std::printf("script texture frames baked whole: %d of %d\n", kFrames - wrong, kFrames);
    JAGE_CHECK(wrong == 0);
    o = rn::FrameOverride{};
    jage::jobs::stop();
}

// A texture added between frames of the frame path is shader readable after the next one: its mip-limit copies then raise no layer message.
JAGE_TEST(runtime, a_texture_added_between_frames_is_shader_readable_for_its_mip_limit_copies) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    jage::rhi::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    jage::rendergraph::Graph graph(*dev);
    const auto frame = [&](int f) {
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, f == 0 ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, jage::rhi::ResourceState::CopySource);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
    };
    frame(0);
    dev->wait_idle();
    std::vector<jage::assets::Image> mips;
    for (std::uint32_t s = 64; s >= 1; s /= 2) {
        jage::assets::Image img;
        img.width = img.height = s;
        img.pixels.assign(static_cast<std::size_t>(s) * s * 4, static_cast<std::uint8_t>(s));
        mips.push_back(std::move(img));
    }
    rn::TextureStore& t = renderer.textures();
    const jage::rhi::ValidationCount before = jage::rhi::validation_count_in_process();
    JAGE_CHECK(t.add_mips("frame-path-texture", mips) != 0);
    frame(1);
    t.stage_mip_limit(2);
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_read());
    renderer.submit_texture_uploads();
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_ready());
    const std::uint32_t rebound = t.commit_mip_limit();
    frame(2);
    dev->wait_idle();
    const jage::rhi::ValidationCount after = jage::rhi::validation_count_in_process();
    std::printf("    %u textures rebound at mip limit 2 after a frame: %llu layer messages (validating devices %u)\n", rebound, static_cast<unsigned long long>(after.messages - before.messages), after.devices);
    JAGE_CHECK(rebound >= 1 && t.mip_count("frame-path-texture") == 5);
    JAGE_CHECK(after.messages == before.messages);
    dev->destroy(target);
    jage::jobs::stop();
}

namespace {
// Adds one mip chain to the texture store from prepare, inside the frame's recording, when armed.
struct TextureDuringRecording final : rn::RendererFeature {
    bool armed = false;
    [[nodiscard]] std::string_view name() const noexcept override { return "texture-during-recording"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void prepare(rn::Renderer& renderer, const rn::RenderSettings&) override {
        if (!armed) return;
        armed = false;
        std::vector<jage::assets::Image> mips;
        for (std::uint32_t s = 64; s >= 1; s /= 2) {
            jage::assets::Image img;
            img.width = img.height = s;
            img.pixels.assign(static_cast<std::size_t>(s) * s * 4, static_cast<std::uint8_t>(s));
            mips.push_back(std::move(img));
        }
        JAGE_CHECK(renderer.textures().add_mips("recording-texture", mips) != 0);
    }
    void record(rn::FeatureFrame&) override {}
};
}  // namespace

// A texture added while a frame records is shader readable after that frame: its mip-limit copies then raise no layer message.
JAGE_TEST(runtime, a_texture_added_while_a_frame_records_is_shader_readable_after_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    auto feature = std::make_unique<TextureDuringRecording>();
    TextureDuringRecording* maker = feature.get();
    renderer.add_feature(std::move(feature));
    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    jage::rhi::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    jage::rendergraph::Graph graph(*dev);
    const auto frame = [&](int f) {
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, f == 0 ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, jage::rhi::ResourceState::CopySource);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
    };
    frame(0);
    dev->wait_idle();
    rn::TextureStore& t = renderer.textures();
    const jage::rhi::ValidationCount before = jage::rhi::validation_count_in_process();
    maker->armed = true;
    frame(1);
    JAGE_CHECK(t.find("recording-texture") != 0);
    t.stage_mip_limit(2);
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_read());
    renderer.submit_texture_uploads();
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_ready());
    const std::uint32_t rebound = t.commit_mip_limit();
    frame(2);
    dev->wait_idle();
    const jage::rhi::ValidationCount after = jage::rhi::validation_count_in_process();
    std::printf("    %u textures rebound at mip limit 2 after the recording frame: %llu layer messages (validating devices %u)\n", rebound, static_cast<unsigned long long>(after.messages - before.messages), after.devices);
    JAGE_CHECK(rebound >= 1 && t.mip_count("recording-texture") == 5);
    JAGE_CHECK(after.messages == before.messages);
    dev->destroy(target);
    jage::jobs::stop();
}

// new Material(graphMaterial): a copy of a shader graph material draws with the graph's program and its own property block.
JAGE_TEST(runtime, a_copy_of_a_shader_graph_material_keeps_its_graph_and_takes_its_own_values) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::string path = p::join(JAGE_GRAPH_FIXTURES, "flash.shadergraph.json");
    auto source = std::make_shared<rn::GraphMaterialSource>();
    source->assets_dir = std::string(p::parent_path(path));
    JAGE_CHECK(jage::shadergraph::load_graph(path, source->graph, error));
    jage::core::json::Value material = jage::shadergraph::default_material(source->graph, p::file_name(path), "fx");
    material.set("render_queue", jage::core::json::Value(3020));
    constexpr std::uint64_t kAsset = 0x7f00000000000042ull;
    renderer.bind_graph_material_asset(kAsset, source, material);
    std::vector<std::string> issues;
    const std::uint32_t original = rn::load_graph_material(renderer.materials(), renderer.textures(), "asset/fx", material, source->assets_dir, {}, issues);
    rn::RuntimeMaterial copy = *renderer.graph_material_asset(kAsset);
    float round = -1;
    JAGE_CHECK(copy.is_graph() && copy.shader() == "ShaderGraph" && copy.get_float("_DepthFade", round) && round == 0.5f);
    JAGE_CHECK(copy.set_float("_DepthFade", 0) && copy.get_float("_DepthFade", round) && round == 0.0f && !copy.set_float("_Glow", 1));
    const std::uint64_t id = renderer.create_material("copy", copy);
    renderer.sync_runtime_assets();
    const std::uint32_t index = renderer.bound_material(id);
    const rn::GpuMaterial* a = renderer.materials().record(original);
    const rn::GpuMaterial* b = renderer.materials().record(index);
    JAGE_CHECK(a != nullptr && b != nullptr && index != original && renderer.materials().shader_of(index) == renderer.materials().shader_of(original));
    JAGE_CHECK(b->queue == 3020 && (b->flags & rn::kTransparent) != 0);
    // the two property blocks differ in the one value the copy set
    const std::span<const std::uint32_t> of_a = renderer.materials().graph_block_words(original), of_b = renderer.materials().graph_block_words(index);
    int differ = 0;
    for (std::size_t w = 0; w < of_a.size() && w < of_b.size(); ++w) if (of_a[w] != of_b[w]) ++differ;
    JAGE_CHECK(differ == 1);
    // the asset keeps its value
    JAGE_CHECK(renderer.graph_material_asset(kAsset)->get_float("_DepthFade", round) && round == 0.5f);
}

// Bug: a copy of a shader graph material read a normal map whose green points down as if it pointed up.
JAGE_TEST(runtime, a_picture_of_a_shader_graph_copy_has_the_pixels_of_its_import) {
    const jage::test::TempDir dir("runtime-graph-picture", false);
    const std::string assets_dir = p::join(dir.path(), "assets"), file = p::join(assets_dir, "rock_normal.png");
    jage::assets::Image bump;
    bump.width = bump.height = 4;
    bump.pixels.assign(std::size_t{4} * 4 * 4, 255);
    for (std::size_t i = 0; i < bump.pixels.size(); i += 4) { bump.pixels[i] = 128; bump.pixels[i + 1] = 55; }
    jage::assets::Manifest manifest;
    jage::assets::ManifestEntry entry;
    entry.id = jage::assets::AssetId::random();
    entry.path = "rock_normal.png";
    entry.settings = jage::core::json::Value(jage::core::json::Object{{"normal_green", jage::core::json::Value("down")}});
    (void)manifest.add(entry);
    JAGE_CHECK(p::create_directories(assets_dir) && p::write_file(file, jage::assets::encode_png(bump)));
    jage::assets::Image seen;
    std::string error;
    JAGE_CHECK(rn::read_graph_picture(rn::graph_guid_map(manifest, assets_dir), "rock_normal.png", file, seen, error) && seen.pixels.size() == bump.pixels.size() && seen.pixels[1] == 200);
    // the same picture as the opacity of itself, and an opacity map that did not ship
    rn::GraphGuidMap opacity;
    opacity.pixels["rock_normal.png"].alpha_map = "rock_normal.png";
    JAGE_CHECK(rn::read_graph_picture(opacity, "rock_normal.png", file, seen, error) && seen.pixels[3] == 128);
    opacity.pixels["rock_normal.png"].alpha_map = "gone.png";
    JAGE_CHECK(rn::read_graph_picture(opacity, "rock_normal.png", file, seen, error) && seen.pixels[3] == 255);
}

// A value write on a shader graph copy goes into its property block; the queue, a keyword or a texture records it again.
JAGE_TEST(runtime, a_value_write_on_a_shader_graph_copy_updates_its_block_without_a_new_record) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::string path = p::join(JAGE_GRAPH_FIXTURES, "flash.shadergraph.json");
    auto source = std::make_shared<rn::GraphMaterialSource>();
    source->assets_dir = std::string(p::parent_path(path));
    JAGE_CHECK(jage::shadergraph::load_graph(path, source->graph, error));
    constexpr std::uint64_t kAsset = 0x7f00000000000043ull;
    renderer.bind_graph_material_asset(kAsset, source, jage::shadergraph::default_material(source->graph, p::file_name(path), "fx"));
    const std::uint64_t id = renderer.create_material("copy", *renderer.graph_material_asset(kAsset));
    renderer.sync_runtime_assets();
    const std::uint32_t index = renderer.bound_material(id);
    JAGE_CHECK(index != 0xFFFFFFFFu && renderer.runtime_material_records() == 1 && renderer.runtime_material_value_updates() == 0);
    const std::uint64_t revision = renderer.materials().revision(index);
    // the write: no record, and the block holds what a new record of the same material holds
    JAGE_CHECK(renderer.runtime_material(id)->set_float("_DepthFade", 0.25f));
    renderer.sync_runtime_assets();
    JAGE_CHECK(renderer.runtime_material_records() == 1 && renderer.runtime_material_value_updates() == 1 && renderer.bound_material(id) == index);
    JAGE_CHECK(renderer.materials().revision(index) != revision);
    std::vector<std::string> issues;
    const std::uint32_t fresh = rn::load_graph_material(renderer.materials(), renderer.textures(), "fresh", renderer.runtime_material(id)->graph_material(), source->assets_dir, {}, issues);
    const rn::GpuMaterial* a = renderer.materials().record(index);
    const rn::GpuMaterial* b = renderer.materials().record(fresh);
    JAGE_CHECK(a != nullptr && b != nullptr && fresh != index);
    const std::span<const std::uint32_t> of_a = renderer.materials().graph_block_words(index), of_b = renderer.materials().graph_block_words(fresh);
    const float quarter = 0.25f;
    std::uint32_t quarter_bits = 0;
    std::memcpy(&quarter_bits, &quarter, 4);
    int differ = 0, written = 0;
    for (std::size_t w = 0; w < of_a.size() && w < of_b.size(); ++w) {
        if (of_a[w] != of_b[w]) ++differ;
        if (of_a[w] == quarter_bits) ++written;
    }
    JAGE_CHECK(differ == 0 && written == 1);
    // the queue is the record's
    renderer.runtime_material(id)->set_render_queue(3030);
    renderer.sync_runtime_assets();
    JAGE_CHECK(renderer.runtime_material_records() == 2 && renderer.runtime_material_value_updates() == 1 && renderer.materials().record(index)->queue == 3030);
    // so are the temporal response and the reactive scale, by setter and by name
    rn::RuntimeMaterial* copy = renderer.runtime_material(id);
    JAGE_CHECK(copy->temporal_response() == rn::TemporalResponse::Auto && copy->reactive_scale() == 1.0f);
    copy->set_temporal_response(rn::TemporalResponse::SurfaceReactive);
    JAGE_CHECK(copy->set_float("reactive_scale", 0.4f));
    renderer.sync_runtime_assets();
    const rn::GpuMaterial* stated = renderer.materials().record(renderer.bound_material(id));
    JAGE_CHECK(renderer.runtime_material_records() == 3 && stated != nullptr && rn::temporal_response(*stated) == rn::TemporalResponse::SurfaceReactive && std::fabs(rn::reactive_scale(*stated) - 0.4f) < 0.003f);
    float got = -1.0f;
    JAGE_CHECK(copy->get_float("temporal_response", got) && got == 5.0f && copy->get_float("reactive_scale", got) && std::fabs(got - 0.4f) < 1e-6f);
    JAGE_CHECK(!copy->set_float("temporal_response", 3.0f) && copy->temporal_response() == rn::TemporalResponse::SurfaceReactive);
    JAGE_CHECK(!copy->set_float("temporal_response", std::nanf("")) && !copy->set_float("temporal_response", INFINITY) && !copy->set_float("temporal_response", 1.5f) && !copy->set_float("reactive_scale", std::nanf("")));
    JAGE_CHECK(copy->temporal_response() == rn::TemporalResponse::SurfaceReactive && std::fabs(copy->reactive_scale() - 0.4f) < 1e-6f);
    JAGE_CHECK(copy->get_float("lying_snow", got) && got == 1.0f && copy->set_float("lying_snow", 0.0f) && !copy->set_float("lying_snow", 0.5f));
    renderer.sync_runtime_assets();
    stated = renderer.materials().record(renderer.bound_material(id));
    JAGE_CHECK(!copy->lying_snow() && stated != nullptr && (stated->features & rn::GpuMaterial::kFeatureNoSnow) != 0);
    JAGE_CHECK(copy->set_float("lying_snow", 1.0f) && copy->graph_material().find("lying_snow") == nullptr);
    JAGE_CHECK(copy->set_float("temporal_response", 0.0f) && copy->set_float("reactive_scale", 1.0f));
    JAGE_CHECK(copy->graph_material().find("temporal_response") == nullptr && copy->graph_material().find("reactive_scale") == nullptr);
}

// Draws without entities (manual 15): a queued draw is the entity's draw in the camera and the shadows, culled by its
// flags and bounds, and gone after its frame.
JAGE_TEST(runtime, draws_without_entities_match_their_entities_in_every_pass_and_last_one_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::DrawScene s;
    JAGE_CHECK(rn::build_draw_scene(renderer, world, true, s, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.sun_shadow_cache = false;  // the counts compare every sun level's casters frame by frame
    // the depth-normals prepass runs too: the ambient occlusion asks for it
    { rn::AmbientOcclusionSettings ao; ao.temporal = false; renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao)); }
    std::vector<std::uint8_t> entities, drawn, again, image;
    JAGE_CHECK(renderer.render_to_image(world, settings, entities, error));
    const rn::RenderStats es = renderer.stats();
    JAGE_CHECK(es.visible == 7 && es.buckets == 3 && es.shadow_casters > 0 && es.drawn_instances == 0 && es.depth_normals);
    for (const jage::ecs::Entity e : s.entities) world.destroy(e);
    world.advance_tick();
    auto queue = [&](rn::ShadowCastingMode mode, std::uint32_t layers) {
        for (std::uint32_t sub = 0; sub < 2; ++sub) {
            rn::DrawParams p;
            p.mesh = s.box; p.submesh = sub; p.material = s.materials[sub]; p.shadow_casting_mode = mode; p.layers = layers;
            if (sub == 0) for (const rn::Mat4& m : s.boxes) renderer.draw_mesh(p, m);  // the tops one by one, the sides in one call
            else renderer.draw_mesh_instanced(p, s.boxes);
        }
    };
    queue(rn::ShadowCastingMode::On, 1);
    JAGE_CHECK(renderer.queued_draws() == 4);
    JAGE_CHECK(renderer.render_to_image(world, settings, drawn, error));
    const rn::RenderStats ds = renderer.stats();
    JAGE_CHECK(ds.visible == 7 && ds.drawn_instances == 6 && ds.buckets == es.buckets && ds.triangles == es.triangles && ds.shadow_casters == es.shadow_casters && ds.shadow_triangles == es.shadow_triangles);
    JAGE_CHECK(jage::rhi::compare_reference(entities, drawn, 0) == 0);
    // the draws ended with their frame
    JAGE_CHECK(renderer.queued_draws() == 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().visible == 1 && renderer.stats().drawn_instances == 0);
    JAGE_CHECK(jage::rhi::compare_reference(entities, image, 4) > 500);
    // the same calls give the same bytes
    queue(rn::ShadowCastingMode::On, 1);
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == drawn);
    // shadow flags: Off casts nothing, ShadowsOnly casts and stays out of the camera
    queue(rn::ShadowCastingMode::Off, 1);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().drawn_instances == 6 && renderer.stats().shadow_casters < ds.shadow_casters);
    const std::uint32_t floor_casters = renderer.stats().shadow_casters;
    JAGE_CHECK(jage::rhi::compare_reference(drawn, image, 4) > 100);
    queue(rn::ShadowCastingMode::ShadowsOnly, 1);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().drawn_instances == 0 && renderer.stats().shadow_casters == ds.shadow_casters && floor_casters < ds.shadow_casters);
    // layers: a draw on no layer of the camera stays out
    queue(rn::ShadowCastingMode::On, 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().visible == 1);
    // bounds: given ones cull the draw whole, in the camera and the shadow views
    rn::DrawParams p;
    p.mesh = s.box; p.submesh = 1; p.material = s.materials[1];
    p.has_bounds = true; p.bounds_min = {100, 100, 100}; p.bounds_max = {101, 101, 101};
    // the far box moves the fitted shadow reach and so the sun's levels: its casting twin counts the floor's casters under the same levels
    p.shadow_casting_mode = rn::ShadowCastingMode::Off;
    renderer.draw_mesh_instanced(p, s.boxes);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().drawn_instances == 0);
    const std::uint32_t far_floor_casters = renderer.stats().shadow_casters;
    p.shadow_casting_mode = rn::ShadowCastingMode::On;
    renderer.draw_mesh_instanced(p, s.boxes);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().drawn_instances == 0 && renderer.stats().shadow_casters == far_floor_casters && far_floor_casters >= floor_casters);
    p.bounds_min = {-3, -1, -3}; p.bounds_max = {3, 2, 3};
    const std::uint32_t values[3] = {5, 6, 7};
    renderer.draw_mesh_instanced(p, s.boxes, values);
    JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && renderer.stats().drawn_instances == 3);
    // a user value per instance reaches the instances
    std::uint32_t seen = 0;
    for (const rn::ExtractedInstance& e : renderer.extracted()) if (e.drawn) seen += e.user_value;
    JAGE_CHECK(seen == 18);
    // a count of user values that is not the instances' is refused
    renderer.draw_mesh_instanced(p, s.boxes, std::span<const std::uint32_t>(values, 2));
    JAGE_CHECK(renderer.queued_draws() == 0);
    jage::jobs::stop();
}

// Packed vertex streams (manual 15): the stream uploads as it is, every pass decodes it to the float twin's pixels, and a
// released mesh holds no CPU copy while it keeps drawing.
JAGE_TEST(runtime, a_packed_vertex_stream_draws_as_its_float_twin_and_a_released_mesh_keeps_no_cpu_copy) {
    {
        rn::DynamicMesh m;
        const std::uint8_t bytes[24] = {};
        const rn::VertexElement no_position[] = {{rn::VertexAttribute::Normal, rn::VertexFormat::SNorm8, 4}};
        const rn::VertexElement three_bytes[] = {{rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3}, {rn::VertexAttribute::Normal, rn::VertexFormat::SNorm8, 3}};
        const rn::VertexElement twice[] = {{rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3}, {rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3}};
        const rn::VertexElement fine[] = {{rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3}};
        JAGE_CHECK(!m.set_vertex_stream(no_position, 1, std::span<const std::uint8_t>(bytes, 4)) && !m.set_vertex_stream(three_bytes, 1, std::span<const std::uint8_t>(bytes, 15)));
        JAGE_CHECK(!m.set_vertex_stream(twice, 1, std::span<const std::uint8_t>(bytes, 24)) && !m.set_vertex_stream(fine, 2, std::span<const std::uint8_t>(bytes, 12)) && !m.packed());
        JAGE_CHECK(m.set_vertex_stream(fine, 2, std::span<const std::uint8_t>(bytes, 24)) && m.packed() && m.vertex_count() == 2 && m.vertex_stride() == 12 && !m.set_normals(std::vector<sc::Vec3>(2)));
        // float positions make it a float mesh again
        JAGE_CHECK(m.set_positions(std::vector<sc::Vec3>(3)) && !m.packed() && m.vertex_count() == 3);
        // LOD ranges do not outlive their index list: a shorter list drops them, and so does the refill after a release
        const std::uint32_t nine[] = {0, 1, 2, 0, 1, 2, 0, 1, 2}, three[] = {0, 1, 2};
        const rn::LodRange ranges[] = {{0, 6}, {6, 3}};
        m.set_lod_count(2);
        JAGE_CHECK(m.set_indices(nine) && m.set_lods(0, ranges) && m.lods(0).size() == 2);
        JAGE_CHECK(m.set_indices(three) && m.lods(0).empty());
        JAGE_CHECK(m.set_indices(nine) && m.set_lods(0, ranges) && m.lods(0).size() == 2);
        m.release_after_upload();
        m.release_cpu_copy();
        JAGE_CHECK(!m.readable() && m.lods(0).size() == 2 && m.index_count(0) == 9);
        JAGE_CHECK(m.set_positions(std::vector<sc::Vec3>(3)) && m.lods(0).empty() && m.set_indices(three) && m.lods(0).empty());
    }
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer render steps")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::DrawScene s;
    JAGE_CHECK(rn::build_draw_scene(renderer, world, false, s, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    { rn::AmbientOcclusionSettings ao; ao.temporal = false; renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao)); }
    auto queue = [&](std::uint64_t mesh) {
        for (std::uint32_t sub = 0; sub < 2; ++sub) {
            rn::DrawParams p;
            p.mesh = mesh; p.submesh = sub; p.material = s.materials[sub];
            renderer.draw_mesh_instanced(p, s.boxes);
        }
    };
    std::vector<std::uint8_t> floats, packed, released, refilled, unshadowed;
    // without shadows the two are the same picture: the forward pass and the prepass decode the packed stream to the floats
    rn::RenderSettings flat = settings;
    flat.shadows = false;
    queue(s.box);
    JAGE_CHECK(renderer.render_to_image(world, flat, floats, error));
    queue(s.packed_box);
    JAGE_CHECK(renderer.render_to_image(world, flat, unshadowed, error) && renderer.stats().drawn_instances == 6 && renderer.stats().depth_normals);
    JAGE_CHECK(jage::rhi::compare_reference(floats, unshadowed, 1) == 0);
    // with shadows the packed boxes cast as the float ones do; the float mesh's shadow stream holds its normals as
    // unorm8 (0 reads 0.004), so its normal bias moves a shadow's edge by less than a pixel against the packed mesh's
    queue(s.box);
    renderer.empty_sun_shadow_cache();  // each shadowed frame draws every sun tile: the second would keep the first's static tiles and count fewer casters
    JAGE_CHECK(renderer.render_to_image(world, settings, floats, error));
    const rn::RenderStats fs = renderer.stats();
    queue(s.packed_box);
    renderer.empty_sun_shadow_cache();
    JAGE_CHECK(renderer.render_to_image(world, settings, packed, error));
    JAGE_CHECK(renderer.stats().drawn_instances == 6 && renderer.stats().shadow_casters == fs.shadow_casters && renderer.stats().shadow_triangles == fs.shadow_triangles);
    // the warm-up built the packed layout's shadow, depth-normals and forward pipelines: no pass built one on a job thread
    JAGE_CHECK(renderer.late_pipelines() == 0);
    const std::size_t edge = jage::rhi::compare_reference(floats, packed, 4), cast = jage::rhi::compare_reference(unshadowed, packed, 4);
    std::printf("    packed against float with shadows: %zu bytes beyond four levels; its shadows change %zu bytes\n", edge, cast);
    JAGE_CHECK(cast > 1000 && edge * 20 < cast);
    // the store holds the stream as it came: 20 bytes a vertex, no shadow stream, the mesh's bounds from its half floats
    const std::uint32_t entry = renderer.meshes().find("runtime-mesh/draws-packed-box/1");
    const rn::GpuMesh* gpu = renderer.meshes().mesh(entry);
    JAGE_CHECK(gpu != nullptr && gpu->layout != 0 && renderer.meshes().layout(gpu->layout)->stride == 20 && !gpu->lods[0].shadow.valid());
    JAGE_CHECK(near(gpu->bounds_min.x, -0.5f, 1e-6f) && near(gpu->bounds_max.y, 0.5f, 1e-6f));
    const rn::GpuMesh* float_gpu = renderer.meshes().mesh(renderer.meshes().find("runtime-mesh/draws-box/1"));
    JAGE_CHECK(float_gpu != nullptr && float_gpu->layout == 0 && float_gpu->lods[0].shadow.valid());
    // upload and release: the next upload drops the CPU copy of a packed and of a float mesh, both keep drawing
    rn::DynamicMesh& pm = *renderer.dynamic_mesh(s.packed_box);
    rn::DynamicMesh& fm = *renderer.dynamic_mesh(s.box);
    JAGE_CHECK(pm.readable() && pm.cpu_bytes() >= 24 * 20 + 36 * 4 && fm.cpu_bytes() > 0);
    pm.release_after_upload();
    fm.release_after_upload();
    queue(s.packed_box);
    JAGE_CHECK(renderer.render_to_image(world, settings, released, error) && released == packed);
    JAGE_CHECK(!pm.readable() && pm.cpu_bytes() == 0 && pm.vertex_count() == 24 && pm.index_count(0) == 6 && pm.index_count(1) == 30 && pm.indices(1).empty() && pm.vertex_bytes().empty());
    JAGE_CHECK(!fm.readable() && fm.cpu_bytes() == 0 && fm.vertex_count() == 24 && fm.positions().empty());
    queue(s.box);
    JAGE_CHECK(renderer.render_to_image(world, settings, released, error) && released == floats);
    // bounds of a released mesh change without a refill; a write refills it whole and it reads again
    pm.set_bounds({-1, -1, -1}, {1, 1, 1});
    queue(s.packed_box);
    JAGE_CHECK(renderer.render_to_image(world, settings, released, error) && !pm.readable() && near(renderer.meshes().mesh(entry)->bounds_max.x, 1.0f, 1e-6f));
    const std::vector<rn::VertexElement> layout = rn::packed_box_layout();
    JAGE_CHECK(pm.set_vertex_stream(layout, 24, rn::packed_box_vertices()) && pm.readable() && pm.index_count(0) == 0);
    JAGE_CHECK(pm.set_indices(rn::box_indices(0), 0) && pm.set_indices(rn::box_indices(1), 1) && pm.cpu_bytes() > 0);
    queue(s.packed_box);
    JAGE_CHECK(renderer.render_to_image(world, settings, refilled, error) && refilled == packed && pm.readable());
    jage::jobs::stop();
}

// Indirect draws (manual 15): the graph places each instance from its element of the draw's buffer, in the camera and the
// shadow views, and a part of the buffer updates alone.
JAGE_TEST(runtime, an_indirect_draw_places_its_instances_from_the_draw_buffer_in_the_camera_and_the_shadows) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::DrawScene s;
    JAGE_CHECK(rn::build_draw_scene(renderer, world, false, s, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.sun_shadow_cache = false;  // the bounds tests count the camera view's shadow draws in each frame
    // the ambient occlusion asks for the depth-normals prepass, which draws the indirect buckets too
    { rn::AmbientOcclusionSettings ao; ao.temporal = false; renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao)); }
    // a lit graph whose vertex stage adds the instance's offset from the draw's buffer to the object position
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    sg::Graph g = sg::new_graph("draws-test/offset", sg::TargetMaterial::Lit);
    std::string position, call, block;
    json::Value space = json::Value(json::Object{});
    space.set("space", json::Value("object"));
    json::Value fn = json::Value(json::Object{});
    fn.set("function", json::Value("InstanceOffset"));
    fn.set("source_type", json::Value("string"));
    // word 9 lies past the element of four words: it reads 0, not the x of the element two further on
    fn.set("body", json::Value("Out = PositionOS + (sg_draw_has_data() ? sg_draw_float3(1u) : float3(0.0, 0.0, 0.0)) + float3(0.0, sg_draw_float(9u), 0.0);"));
    const auto port = [](int id, const char* name) { json::Value v = json::Value(json::Object{}); v.set("id", json::Value(id)); v.set("name", json::Value(name)); v.set("type", json::Value("vector3")); return v; };
    json::Array ins, outs;
    ins.push_back(port(0, "PositionOS"));
    outs.push_back(port(1, "Out"));
    fn.set("inputs", json::Value(std::move(ins)));
    fn.set("outputs", json::Value(std::move(outs)));
    for (const std::string& b : g.vertex_blocks) if (g.find_node(b)->setting("descriptor") == "VertexDescription.Position") block = b;
    if (block.empty()) (void)sg::add_block(g, "VertexDescription.Position", block, error);
    const bool built = sg::add_node(g, "Position", 0, 0, space, position, error) && sg::add_node(g, "CustomFunction", 0, 0, fn, call, error) && sg::connect(g, position, 0, call, 0, error) && !block.empty() && sg::connect(g, call, 1, block, 0, error);
    if (!built) std::printf("    graph: %s\n", error.c_str());
    json::Value material = sg::default_material(g, "draws-test/offset", "offset");
    material.set("textures", json::Value(json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t index = rn::add_graph_material(renderer.materials(), renderer.textures(), "draws-test/offset", g, "draws-test/offset", material, none, sg::GenerateOptions{}, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(built && issues.empty() && index != 0xFFFFFFFFu);
    constexpr std::uint64_t kGraphMaterial = 0x7f00000000000488ull;
    renderer.bind_material(kGraphMaterial, index);
    // the reference: the three boxes as instances of the graph, which reads no draw data there
    rn::DrawParams p;
    p.mesh = s.packed_box; p.submesh = 1; p.material = kGraphMaterial;
    std::vector<std::uint8_t> instanced, indirect, culled, moved;
    renderer.draw_mesh_instanced(p, s.boxes);
    JAGE_CHECK(renderer.render_to_image(world, settings, instanced, error));
    const rn::RenderStats is = renderer.stats();
    JAGE_CHECK(is.drawn_instances == 3 && is.indirect_draws == 0 && is.shadow_casters > 0);
    // the same boxes from a buffer: elements of a pad word and the offset, written in two parts, the draw's three from element 2 on
    struct Element { std::uint32_t pad; float x, y, z; };
    const std::uint64_t buffer = renderer.create_draw_buffer("offsets", 8, sizeof(Element));
    JAGE_CHECK(buffer != 0 && renderer.draw_buffer_size(buffer)[0] == 8 && renderer.draw_buffer_size(buffer)[1] == 16 && renderer.create_draw_buffer("odd", 4, 6) == 0 && renderer.create_draw_buffer("huge", 0xFFFFFFFFu, 16) == 0);
    Element elements[3];
    for (int i = 0; i < 3; ++i) elements[i] = Element{0, s.boxes[static_cast<std::size_t>(i)].m[12], s.boxes[static_cast<std::size_t>(i)].m[13], s.boxes[static_cast<std::size_t>(i)].m[14]};
    auto bytes_of = [](const Element* e, std::size_t n) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(e), n * sizeof(Element)); };
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 2)) && renderer.set_draw_buffer_data(buffer, 4, bytes_of(elements + 2, 1)) && !renderer.set_draw_buffer_data(buffer, 7, bytes_of(elements, 2)));
    const rn::IndirectCommand command{0, 3, 0, 0, 2};
    p.has_bounds = true; p.bounds_min = {-3, -1, -3}; p.bounds_max = {3, 2, 3};
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, indirect, error));
    const rn::RenderStats ds = renderer.stats();
    JAGE_CHECK(ds.indirect_draws == 1 && ds.indirect_shadow_draws > 0 && ds.drawn_instances == 0 && ds.triangles == is.triangles && ds.depth_normals);
    JAGE_CHECK(jage::rhi::compare_reference(instanced, indirect, 1) == 0);
    // the draw's bounds cull it whole
    p.bounds_min = {100, 100, 100}; p.bounds_max = {101, 101, 101};
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && renderer.stats().indirect_draws == 0 && renderer.stats().indirect_shadow_draws == 0);
    // bounds per command cull each command on its own: of two commands the one outside the view stays out
    // (behind the camera and within the scene's reach, so the cascades' far end stays)
    p.bounds_min = {-3, -1, -3}; p.bounds_max = {3, 3, 9};
    const rn::IndirectCommand two[2] = {command, command};
    const rn::DrawBounds boxes[2] = {{{-3, -1, -3}, {3, 2, 3}}, {{0, 0, 8}, {1, 1, 9}}};
    JAGE_CHECK(!renderer.draw_mesh_indirect(p, buffer, two, rn::Mat4{}, std::span<const rn::DrawBounds>(boxes, 1)));
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, two, rn::Mat4{}, boxes));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && renderer.stats().indirect_draws == 1 && culled == indirect);
    // a base vertex moves a command's indices: the top face's reach vertex 11 of 24, so 12 still draws and 13 does not
    rn::DrawParams top = p;
    top.submesh = 0;
    const rn::IndirectCommand inside{0, 3, 0, 12, 2}, past{0, 3, 0, 13, 2};
    JAGE_CHECK(renderer.draw_mesh_indirect(top, buffer, std::span<const rn::IndirectCommand>(&inside, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && renderer.stats().indirect_draws == 1);
    JAGE_CHECK(renderer.draw_mesh_indirect(top, buffer, std::span<const rn::IndirectCommand>(&past, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && renderer.stats().indirect_draws == 0);
    // one element written alone moves one box
    p.bounds_min = {-3, -1, -3}; p.bounds_max = {3, 3, 3};
    const Element original_offset = elements[1];
    elements[1].y += 1;
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1)));
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, moved, error) && renderer.stats().indirect_draws == 1);
    JAGE_CHECK(jage::rhi::compare_reference(indirect, moved, 4) > 200);
    // Keep the old contents until handover, even after the caller has reused the source.
    const auto draw_offsets = [&](const std::vector<std::uint8_t>& expected) {
        JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
        JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && culled == expected);
    };
    elements[1] = original_offset;
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1), true));
    elements[1].y += 1;
    draw_offsets(moved);
    JAGE_CHECK(renderer.has_staged_draw_buffers() && renderer.apply_staged_draw_buffers() && !renderer.has_staged_draw_buffers());
    draw_offsets(indirect);
    // Join disjoint spans, then overwrite the middle element. The last writer wins.
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 4, bytes_of(elements, 1), true));
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements + 2, 1), true));
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 3), true));
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements, 1), true));
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1), true));
    JAGE_CHECK(renderer.apply_staged_draw_buffers());
    draw_offsets(moved);
    elements[1] = original_offset;
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1)));
    draw_offsets(indirect);
    // The third instance survives a prefix move and then a bridge over two distinct spans.
    const rn::IndirectCommand shifted{0, 3, 0, 0, 3};
    for (bool bridge : {false, true}) {
        JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 5, bytes_of(elements, 1)));
        if (bridge) JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 1), true));
        JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 4, bytes_of(elements + 1, 2), true));
        const Element prefix[] = {elements[2], elements[0], elements[1]};
        JAGE_CHECK(renderer.set_draw_buffer_data(buffer, bridge ? 2 : 3, bytes_of(prefix + (bridge ? 0 : 1), bridge ? 3 : 2), true));
        JAGE_CHECK(renderer.apply_staged_draw_buffers());
        JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, {&shifted, 1}));
        JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && culled == indirect);
    }
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 3)));
    // A single draw straddles the boundary between two upload submissions.
    constexpr std::uint32_t kFirst = (4u << 20) / sizeof(Element) - 1;
    const auto large = renderer.create_draw_buffer("large-offsets", kFirst + 3, sizeof(Element));
    std::vector<Element> offsets(kFirst + 3);
    std::copy_n(elements, 3, offsets.begin() + kFirst);
    JAGE_CHECK(renderer.set_draw_buffer_data(large, 0, bytes_of(offsets.data(), offsets.size()), true));
    JAGE_CHECK(renderer.apply_staged_draw_buffers());
    const rn::IndirectCommand crossing{0, 3, 0, 0, kFirst};
    JAGE_CHECK(renderer.draw_mesh_indirect(p, large, {&crossing, 1}));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && culled == indirect);
    JAGE_CHECK(renderer.destroy_draw_buffer(large));
    // Submit both device frames before either readback, with the update between their vertex reads.
    namespace r = jage::rhi;
    rn::RenderSettings ldr = settings;
    ldr.scene_hdr = false;
    r::TextureDesc td;
    td.width = ldr.width;
    td.height = ldr.height;
    td.format = r::Format::RGBA8Srgb;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    const auto row = td.width * 4, pitch = r::texture_copy_pitch(row);
    const auto size = static_cast<std::uint64_t>(pitch) * td.height;
    const auto readback = dev->create_buffer({size * 2, r::BufferUsage::CopyDest, r::MemoryKind::Readback, "offsets"});
    r::TextureHandle targets[2];
    jage::rendergraph::Graph graph(*dev);
    for (unsigned i = 0; i < 2; ++i) {
        dev->begin_frame();
        if (i == 1) {
            elements[1].y += 1;
            JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1), true));
            JAGE_CHECK(renderer.apply_staged_draw_buffers());
        }
        JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, {&command, 1}));
        targets[i] = dev->create_texture(td);
        graph.begin();
        const auto target = graph.import_texture(targets[i], r::ResourceState::Common, "offsets");
        renderer.render(world, graph, target, ldr);
        graph.export_resource(target, r::ResourceState::CopySource);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
    }
    dev->wait_idle();
    auto* list = dev->create_command_list(r::QueueType::Graphics, "read-offsets");
    list->begin();
    for (unsigned i = 0; i < 2; ++i) list->copy_texture_to_buffer(targets[i], {}, readback, i * size, pitch);
    list->end();
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, {&list, 1}));
    const auto* pixels = static_cast<const std::uint8_t*>(dev->map(readback));
    JAGE_CHECK(pixels != nullptr);
    std::vector<std::uint8_t> images[2];
    if (pixels != nullptr) {
        for (auto& image : images) for (unsigned y = 0; y < td.height; ++y) {
            image.insert(image.end(), pixels, pixels + row);
            pixels += pitch;
        }
        dev->unmap(readback);
    }
    dev->destroy_command_list(list);
    dev->destroy(readback);
    for (auto t : targets) dev->destroy(t);
    for (unsigned i = 0; i < 2; ++i) {
        elements[1] = original_offset;
        if (i == 1) elements[1].y += 1;
        JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 3, bytes_of(elements + 1, 1)));
        JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, {&command, 1}));
        JAGE_CHECK(renderer.render_to_image(world, ldr, culled, error) && culled == images[i]);
    }
    JAGE_CHECK(images[0] != images[1]);
    elements[1] = original_offset;
    // a command beyond the buffer draws nothing; a destroyed buffer ends its queued draws
    const rn::IndirectCommand beyond{0, 3, 0, 0, 6};
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&beyond, 1)));
    JAGE_CHECK(renderer.render_to_image(world, settings, culled, error) && renderer.stats().indirect_draws == 0);
    JAGE_CHECK(renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 3), true));
    JAGE_CHECK(renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)) && renderer.destroy_draw_buffer(buffer) && renderer.queued_draws() == 0);
    JAGE_CHECK(!renderer.has_staged_draw_buffers() && !renderer.set_draw_buffer_data(buffer, 2, bytes_of(elements, 1), true));
    JAGE_CHECK(!renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
    jage::jobs::stop();
}

// Rebasing moved the queued indirect draws in place: a probe capture before the frame moved them a second time.
JAGE_TEST(runtime, an_indirect_draw_queued_before_a_probe_capture_far_from_the_origin_moves_to_the_render_origin_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    // a lit graph: only a graph reads a draw's buffer
    namespace sg = jage::shadergraph;
    const sg::Graph g = sg::new_graph("origin-test/lit", jage::shadergraph::TargetMaterial::Lit);
    jage::core::json::Value material = sg::default_material(g, "origin-test/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "origin-test/lit", g, "origin-test/lit", material, none, jage::shadergraph::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && graph != 0xFFFFFFFFu);
    const float out = 3 * rn::Renderer::kRenderOriginGrid;
    {
        jage::ecs::Query roots(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
        world.advance_tick();
        for (jage::ecs::ChunkView& v : roots.chunks()) for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) t.position.x += out;
    }
    const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const jage::ecs::Entity probe = world.create(pt);
    world.get<jage::scene::Transform>(probe)->position = {out, 1, 0};
    world.get<rn::ReflectionProbe>(probe)->resolution = 16;
    world.advance_tick();
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    renderer.bind_mesh(5200, ts.mesh_cube);
    renderer.bind_material(5201, graph);
    const std::uint64_t buffer = renderer.create_draw_buffer("origin-indirect", 1, 16);
    rn::DrawParams p;
    p.mesh = 5200; p.material = 5201;
    const rn::IndirectCommand command{0, 1, 0, 0, 0};
    JAGE_CHECK(buffer != 0 && renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1), rn::Mat4::translation(out, 1.5f, -1.0f)));
    jage::assets::Image faces;
    JAGE_CHECK(renderer.capture_reflection_probe(world, settings, probe.id(), faces, error));
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    std::size_t once = 0, twice = 0;
    for (const rn::GpuInstance& r : renderer.instances()) {
        if (r.world[13] != 1.5f || r.world[14] != -1.0f) continue;
        once += r.world[12] == out - renderer.render_origin().x ? 1u : 0u;
        twice += r.world[12] == out - 2 * renderer.render_origin().x ? 1u : 0u;
    }
    std::printf("    render origin %.0f m: the indirect draw's records (camera and shadow views) moved once %zu, twice %zu\n", static_cast<double>(renderer.render_origin().x), once, twice);
    JAGE_CHECK(renderer.render_origin().x == out && renderer.stats().indirect_draws == 1 && once > 0 && twice == 0);
    std::printf("    %u indirect shadow draws, %u frame records\n", renderer.stats().indirect_shadow_draws, renderer.stats().store_frame_records);
    JAGE_CHECK(renderer.stats().indirect_shadow_draws > 0 && renderer.stats().store_frame_records == 1);  // the camera and the shadow views share one record
    JAGE_CHECK(renderer.destroy_draw_buffer(buffer));
    jage::jobs::stop();
}

namespace {
// Asks for a release while the frame records, after its world was extracted.
struct ReleaseWhileRecording final : rn::ProceduralSource {
    bool asked = false;
    void collect(rn::Renderer& renderer, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>&) override {
        if (asked) return;
        renderer.release_unused_assets(jage::scene::AssetUsers(renderer.scene_asset_ids()));
        asked = true;
    }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
};
}  // namespace

// A release asked for while a frame records leaves that frame whole; the next frame start frees the scene's mesh, material and
// texture through the device's deferred destroy, so their GPU objects live until the frames in flight are past (Metal validation on).
JAGE_TEST(runtime, a_release_while_a_frame_records_frees_at_the_next_frame_start_after_the_frames_in_flight) {
    // a hang that other work on the GPU caused fails its buffers: the whole run is made once more (jage/test/gpu.hpp)
    jage::test::expect_clean_gpu([&]() -> jage::test::GpuRun {
        jage::test::GpuRun run;
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
        if (!jage::test::require_graphics_device(dev, "runtime renderer")) return run;
        const bool own_jobs = !jage::jobs::started();
        if (own_jobs) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        constexpr std::uint64_t kMesh = 0x5e1ea5e0000001a1ull, kMaterial = 0x5e1ea5e0000001a2ull;
        // bound as the scene flow binds: the texture the material's binding read goes with the material
        const std::uint32_t mesh = renderer.meshes().add_primitive("release/cube", rn::make_cube(2));
        renderer.bind_mesh(kMesh, mesh);
        renderer.own_asset(kMesh, rn::Renderer::AssetOwner::Scenes, {"release/cube"});
        rn::MaterialAsset asset;
        asset.shader = "Unlit";
        asset.textures["_BaseMap"] = "release/red";
        const rn::MaterialTextureLoader load = [](const std::string&, jage::assets::Image& img) {
            img.width = img.height = 4;
            img.pixels.clear();
            for (int i = 0; i < 16; ++i) img.pixels.insert(img.pixels.end(), {std::uint8_t{255}, std::uint8_t{0}, std::uint8_t{0}, std::uint8_t{255}});
            return true;
        };
        std::vector<std::string> issues;
        rn::TextureStore::TouchLog log;
        renderer.textures().set_touch_log(&log);
        renderer.bind_material(kMaterial, rn::add_material_asset(renderer.materials(), renderer.textures(), "release/red-material", asset, load, issues));
        renderer.textures().set_touch_log(nullptr);
        renderer.own_asset_textures(kMaterial, log, rn::Renderer::AssetOwner::Scenes);
        renderer.own_asset(kMaterial, rn::Renderer::AssetOwner::Scenes, {"release/red-material"});
        const jage::ecs::Entity cube = spawn(world, {0, 1, 0}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
        world.get<rn::MeshRenderer>(cube)->mesh.id = kMesh;
        world.get<rn::MeshRenderer>(cube)->material.id = kMaterial;
        world.advance_tick();
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = 64;
        settings.height = 64;
        JAGE_CHECK(issues.empty() && renderer.textures().find("release/red") != 0);
        // frames back to back, none waited for: the first records while the release is asked for, the second frees at its start
        jage::rhi::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        const jage::rhi::TextureHandle first = dev->create_texture(td), later = dev->create_texture(td);
        jage::rendergraph::Graph graph(*dev);
        ReleaseWhileRecording source;
        renderer.add_procedural_source(&source);
        rn::Renderer::AssetCounts before{};
        for (int f = 0; f < 5; ++f) {
            dev->begin_frame();
            graph.begin();
            const jage::rendergraph::TextureId id = graph.import_texture(f == 0 ? first : later, f <= 1 ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
            renderer.render(world, graph, id, settings);
            graph.export_resource(id, jage::rhi::ResourceState::CopySource);
            JAGE_CHECK(graph.compile());
            graph.execute();
            dev->end_frame();
            if (f == 0) {
                JAGE_CHECK(source.asked && renderer.release_pending() && renderer.bound_mesh(kMesh) != 0);
                renderer.remove_procedural_source(&source);
                before = renderer.asset_counts();
                world.destroy(cube);
                world.advance_tick();
            }
            if (f == 1) JAGE_CHECK(!renderer.release_pending() && renderer.bound_mesh(kMesh) == 0 && renderer.bound_material(kMaterial) == 0xFFFFFFFFu && renderer.textures().find("release/red") == 0);
        }
        dev->wait_idle();
        run.errors = dev->gpu_errors();
        run.recovery = dev->gpu_recovery_errors();
        const rn::Renderer::AssetCounts after = renderer.asset_counts();
        std::printf("    meshes %zu -> %zu, materials %zu -> %zu, textures %zu -> %zu\n", before.meshes, after.meshes, before.materials, after.materials, before.textures, after.textures);
        JAGE_CHECK(after.meshes == before.meshes - 1 && after.materials == before.materials - 1 && after.textures == before.textures - 1);
        JAGE_CHECK(after.freed_meshes == 1 && after.freed_materials == 1 && after.freed_textures == 1);
        // the first frame, in flight when the second freed, drew the cube with its texture
        const std::uint32_t pitch = jage::rhi::texture_copy_pitch(settings.width * 8);
        jage::rhi::BufferDesc rb;
        rb.size = static_cast<std::uint64_t>(pitch) * settings.height;
        rb.memory = jage::rhi::MemoryKind::Readback;
        rb.usage = jage::rhi::BufferUsage::CopyDest;
        const jage::rhi::BufferHandle readback = dev->create_buffer(rb);
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "readback");
        cl->begin();
        cl->copy_texture_to_buffer(first, jage::rhi::TextureRegion{}, readback, 0, pitch);
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
        JAGE_CHECK(bytes != nullptr);
        if (bytes != nullptr) {
            const auto* row = reinterpret_cast<const std::uint16_t*>(bytes + static_cast<std::size_t>(settings.height / 2) * pitch);
            const std::uint16_t* centre = row + static_cast<std::size_t>(settings.width / 2) * 4;
            std::printf("    centre of the first frame %.2f %.2f %.2f\n", static_cast<double>(half_to_float(centre[0])), static_cast<double>(half_to_float(centre[1])), static_cast<double>(half_to_float(centre[2])));
            JAGE_CHECK(half_to_float(centre[0]) > 0.3f && half_to_float(centre[1]) < 0.1f && half_to_float(centre[2]) < 0.1f);
        }
        dev->unmap(readback);
        graph.release();
        dev->destroy_command_list(cl);
        dev->destroy(readback);
        dev->destroy(first);
        dev->destroy(later);
        if (own_jobs) jage::jobs::stop();
        return run;
    });
}

namespace {
// A renderer with a native device and its own jobs, for the release tests.
struct ReleaseRenderer {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    bool own_jobs = false;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::test_scene_settings();
    ReleaseRenderer() {
        if (!dev) return;
        own_jobs = !jage::jobs::started();
        if (own_jobs) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); }
        settings.width = settings.height = 32;
    }
    ~ReleaseRenderer() {
        renderer.reset();
        if (own_jobs) jage::jobs::stop();
    }
    ReleaseRenderer(const ReleaseRenderer&) = delete;
    ReleaseRenderer& operator=(const ReleaseRenderer&) = delete;
    bool frame() {
        std::vector<std::uint8_t> pixels;
        std::string error;
        world.advance_tick();
        return renderer->render_to_image(world, settings, pixels, error);
    }
    // a material asset bound for the scenes whose _BaseMap the binding adds under `texture`
    void scene_material(std::uint64_t id, const std::string& key, const std::string& texture) {
        rn::MaterialAsset asset;
        asset.shader = "Unlit";
        asset.textures["_BaseMap"] = texture;
        const rn::MaterialTextureLoader load = [](const std::string&, jage::assets::Image& img) {
            img.width = img.height = 4;
            img.pixels.assign(64, std::uint8_t{200});
            return true;
        };
        std::vector<std::string> issues;
        rn::TextureStore::TouchLog log;
        renderer->textures().set_touch_log(&log);
        renderer->bind_material(id, rn::add_material_asset(renderer->materials(), renderer->textures(), key, asset, load, issues));
        renderer->textures().set_touch_log(nullptr);
        renderer->own_asset_textures(id, log, rn::Renderer::AssetOwner::Scenes);
        renderer->own_asset(id, rn::Renderer::AssetOwner::Scenes, {key});
    }
    void release_all() { renderer->release_unused_assets(jage::scene::AssetUsers(renderer->scene_asset_ids())); }
};
}  // namespace

// A texture a post binding, a sky or a probe's cube reads stays when the scene material whose binding added it goes, so no binding
// keeps a stale bindless index.
JAGE_TEST(runtime, a_texture_a_post_binding_a_sky_or_a_probe_cube_reads_stays_when_the_material_that_added_it_goes) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    r.scene_material(0x5e1ea5e0000002a1ull, "hold/post-material", "hold/post");
    r.scene_material(0x5e1ea5e0000002a2ull, "hold/sky-material", "hold/sky");
    r.scene_material(0x5e1ea5e0000002a3ull, "hold/cube-material", "hold/cube");
    r.renderer->bind_post_texture("hold/post", r.renderer->textures().find("hold/post"), 4, 4);
    rn::SkyboxMaterial sky;
    sky.shader = std::string(rn::kPanoramaSky);
    sky.textures["panorama"] = "hold/sky";
    r.renderer->bind_skybox(0x5e1ea5e0000002b1ull, sky);
    r.renderer->bind_reflection_cubemap(0x5e1ea5e0000002b2ull, "hold/cube");
    r.release_all();
    JAGE_CHECK(r.frame());
    JAGE_CHECK(r.renderer->bound_material(0x5e1ea5e0000002a1ull) == 0xFFFFFFFFu && r.renderer->asset_counts().freed_materials == 3);
    for (const char* key : {"hold/post", "hold/sky", "hold/cube"}) JAGE_CHECK(r.renderer->textures().find(key) != 0);
    JAGE_CHECK(r.renderer->asset_counts().freed_textures == 0);
}

// A scene's far-field set stays while a loaded scene counts its scene id and goes at the frame start after a count without it.
JAGE_TEST(runtime, a_scenes_far_field_set_goes_once_no_loaded_scene_counts_it) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    jage::assets::HlodProxy proxy;
    proxy.cell_size = 64;
    proxy.members = 1;
    std::string error;
    JAGE_CHECK(r.renderer->add_hlod_proxies("scene:Far", std::span<const jage::assets::HlodProxy>(&proxy, 1), error));
    r.renderer->own_hlod_set("Far", "scene:Far", rn::Renderer::AssetOwner::Scenes);
    jage::scene::AssetUsers loaded(r.renderer->scene_asset_ids());
    loaded.add(jage::scene::scene_asset_id("Far"));
    r.renderer->release_unused_assets(loaded);
    JAGE_CHECK(r.frame() && r.renderer->hlod_proxy_count() == 1);
    r.release_all();
    JAGE_CHECK(r.frame() && r.renderer->hlod_proxy_count() == 0 && r.renderer->asset_counts().freed_environment == 1);
}

// A mesh and material a release freed while an entity still draws them are asked of the binder at the next frame start and drawn.
JAGE_TEST(runtime, a_mesh_and_material_a_release_freed_while_drawn_bind_again_at_the_next_frame_start) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000003a1ull, kMaterial = 0x5e1ea5e0000003a2ull;
    const auto bind_mesh = [&] {
        r.renderer->bind_mesh(kMesh, r.renderer->meshes().add_primitive("rebind/cube", rn::make_cube(2)));
        r.renderer->own_asset(kMesh, rn::Renderer::AssetOwner::Scenes, {"rebind/cube"});
    };
    bind_mesh();
    r.scene_material(kMaterial, "rebind/material", "rebind/texture");
    std::vector<std::pair<std::uint64_t, rn::Renderer::MissedAsset>> asked;
    r.renderer->set_asset_binder([&](std::uint64_t id, rn::Renderer::MissedAsset kind) {
        asked.emplace_back(id, kind);
        if (kind == rn::Renderer::MissedAsset::Mesh) bind_mesh();
        else r.scene_material(kMaterial, "rebind/material", "rebind/texture");
        return true;
    });
    const jage::ecs::Entity cube = spawn(r.world, {0, 0, -4}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
    r.world.get<rn::MeshRenderer>(cube)->mesh.id = kMesh;
    r.world.get<rn::MeshRenderer>(cube)->material.id = kMaterial;
    // a count that missed the entity: the next frame start frees both, the frame after it binds them again
    r.release_all();
    JAGE_CHECK(r.frame() && r.renderer->bound_mesh(kMesh) == 0 && r.renderer->stats().draws == 0);
    JAGE_CHECK(r.frame() && r.renderer->bound_mesh(kMesh) != 0 && r.renderer->bound_material(kMaterial) != 0xFFFFFFFFu);
    JAGE_CHECK(asked.size() == 2 && r.renderer->asset_counts().rebound == 2 && r.renderer->stats().draws > 0);
    JAGE_CHECK(r.frame() && asked.size() == 2);
}

// In play an asset bound at a frame start is one Warning naming it, once per asset however often it is bound there again.
JAGE_TEST(runtime, an_asset_bound_at_a_frame_start_in_play_is_one_warning_naming_it) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000003b1ull, kMaterial = 0x5e1ea5e0000003b2ull;
    const auto bind_mesh = [&] {
        r.renderer->bind_mesh(kMesh, r.renderer->meshes().add_primitive("rebind-warn/cube", rn::make_cube(2)));
        r.renderer->own_asset(kMesh, rn::Renderer::AssetOwner::Scenes, {"rebind-warn/cube"});
    };
    bind_mesh();
    r.scene_material(kMaterial, "rebind-warn/material", "rebind-warn/texture");
    r.renderer->set_asset_binder([&](std::uint64_t, rn::Renderer::MissedAsset kind) {
        if (kind == rn::Renderer::MissedAsset::Mesh) bind_mesh();
        else r.scene_material(kMaterial, "rebind-warn/material", "rebind-warn/texture");
        return true;
    });
    r.renderer->set_rebind_warnings(true);
    struct Warnings {
        std::vector<std::string> lines;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("was bound on a frame of play") != std::string_view::npos) static_cast<Warnings*>(user)->lines.emplace_back(d.message);
        }
    } warnings;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&Warnings::sink, &warnings);
    const jage::ecs::Entity cube = spawn(r.world, {0, 0, -4}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
    r.world.get<rn::MeshRenderer>(cube)->mesh.id = kMesh;
    r.world.get<rn::MeshRenderer>(cube)->material.id = kMaterial;
    for (int round = 0; round < 2; ++round) {
        r.release_all();
        JAGE_CHECK(r.frame() && r.frame() && r.renderer->bound_mesh(kMesh) != 0);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    for (const std::string& l : warnings.lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(warnings.lines.size() == 2 && r.renderer->asset_counts().rebound == 4);
    JAGE_CHECK(warnings.lines.size() == 2 && warnings.lines[0].find("5e1ea5e0000003b") != std::string::npos &&
               warnings.lines[0].find("an asset id written into a component that nothing bound, an asset a release freed while an entity drew it") != std::string::npos);
}

namespace {

// A renderer in play that awaits code-named assets: the awaiter records the ids, the test binds them and ends their reads.
struct AwaitRenderer : ReleaseRenderer {
    std::vector<std::uint64_t> wanted;
    std::vector<std::pair<std::uint64_t, rn::Renderer::MissedAsset>> rebinds;
    std::vector<std::string> warnings, errors;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    bool rebind_binds = true;
    AwaitRenderer() {
        if (!renderer) return;
        renderer->set_asset_binder([this](std::uint64_t id, rn::Renderer::MissedAsset kind) {
            rebinds.emplace_back(id, kind);
            if (!rebind_binds) return false;
            if (kind == rn::Renderer::MissedAsset::Mesh) bind_test_mesh(id);
            else scene_material(id, "await/" + std::to_string(id), "await/texture-" + std::to_string(id));
            return true;
        });
        renderer->set_rebind_warnings(true);
        renderer->set_await_assets(true);
        renderer->set_asset_awaiter([this](std::span<const std::uint64_t> ids) { wanted.insert(wanted.end(), ids.begin(), ids.end()); });
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&AwaitRenderer::sink, this);
    }
    ~AwaitRenderer() { if (renderer) jage::core::set_diagnostic_sink(previous, previous_user); }
    AwaitRenderer(const AwaitRenderer&) = delete;
    AwaitRenderer& operator=(const AwaitRenderer&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<AwaitRenderer*>(user);
        if (d.severity == jage::core::Severity::Warning) self->warnings.emplace_back(d.message);
        if (d.severity == jage::core::Severity::Error) self->errors.emplace_back(d.message);
    }
    void bind_test_mesh(std::uint64_t id) {
        const std::string key = "await/mesh-" + std::to_string(id);
        renderer->bind_mesh(id, renderer->meshes().add_primitive(key, rn::make_cube(2)));
        renderer->own_asset(id, rn::Renderer::AssetOwner::Scenes, {key});
    }
    // the instances the last frame extracted for `e`, and the mesh of its first
    std::size_t rows(jage::ecs::Entity e, std::uint64_t* mesh = nullptr, std::uint64_t* material = nullptr) const {
        std::size_t n = 0;
        for (const rn::ExtractedInstance& x : renderer->extracted()) {
            if (x.entity.id() != e.id()) continue;
            if (n++ == 0) { if (mesh != nullptr) *mesh = x.mesh_key; if (material != nullptr) *material = x.material_key; }
        }
        return n;
    }
    std::size_t played_warnings() const { return static_cast<std::size_t>(std::count_if(warnings.begin(), warnings.end(), [](const std::string& w) { return w.find("was bound on a frame of play") != std::string::npos; })); }
    jage::ecs::Entity renderer_entity(std::uint64_t mesh, std::uint64_t material) {
        const jage::ecs::Entity e = spawn(world, {0, 0, -4}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
        world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
        world.get<rn::MeshRenderer>(e)->material.id = material;
        return e;
    }
};

}  // namespace

// A mesh and a material code names that nothing bound go to the streamer after the extract; the entity draws from the frame both are
// bound, with nothing bound on a frame of play.
JAGE_TEST(runtime, a_mesh_and_material_code_names_unbound_bind_off_the_frame_while_the_entity_waits) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000001578ull, kMaterial = 0x5e1ea5e000001579ull;
    const jage::ecs::Entity e = r.renderer_entity(kMesh, kMaterial);
    std::size_t rows_before = 0;
    for (int f = 0; f < 3; ++f) { JAGE_CHECK(r.frame()); rows_before += r.rows(e); }
    std::printf("    before the bind: %zu rows in 3 frames, rebound %llu, %zu Warnings, wanted %zu ids\n", rows_before, static_cast<unsigned long long>(r.renderer->asset_counts().rebound), r.played_warnings(), r.wanted.size());
    JAGE_CHECK(rows_before == 0);
    JAGE_CHECK(r.wanted.size() == 2 && std::count(r.wanted.begin(), r.wanted.end(), kMesh) == 1 && std::count(r.wanted.begin(), r.wanted.end(), kMaterial) == 1);
    r.bind_test_mesh(kMesh);
    r.scene_material(kMaterial, "await/material", "await/texture");
    r.renderer->finish_awaited_asset(kMesh, true);
    r.renderer->finish_awaited_asset(kMaterial, true);
    std::uint64_t mesh = 0, material = 0;
    JAGE_CHECK(r.frame() && r.rows(e, &mesh, &material) == 1 && mesh == kMesh && material == kMaterial);
    std::printf("    after the bind: rebound %llu, %zu Warnings, %zu rebinds asked\n", static_cast<unsigned long long>(r.renderer->asset_counts().rebound), r.played_warnings(), r.rebinds.size());
    JAGE_CHECK(r.renderer->asset_counts().rebound == 0 && r.played_warnings() == 0 && r.rebinds.empty());
    JAGE_CHECK(r.renderer->await_counts().awaited == 2 && r.renderer->await_counts().pending == 0);
}

// Bug: the light baked while the scene's sky was still read counted as the first one, and the sky's own came frames later
JAGE_TEST(runtime, the_first_light_is_the_one_with_the_sky_the_scene_names) {
    constexpr std::uint64_t kSky = 0x5e1ea5e000003933ull;
    const auto environment = [](ReleaseRenderer& r, std::uint64_t sky) {
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = r.world.create(et);
        r.world.get<rn::Environment>(e)->skybox.id = sky;
        return e;
    };
    const auto probe = [](const rn::Renderer& r) { const auto p = r.ambient_probe(); return std::vector<float>(p.begin(), p.end()); };
    const auto same = [](const std::vector<float>& x, const std::vector<float>& y) {
        return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), [](float p, float q) { return std::fabs(p - q) <= 1e-3f * (1.0f + std::fabs(q)); });
    };
    std::vector<float> whole;
    {
        ReleaseRenderer r;
        if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
        r.renderer->bind_skybox(kSky, rn::default_sky());
        (void)environment(r, kSky);
        JAGE_CHECK(r.frame());
        whole = probe(*r.renderer);
    }
    for (const bool beside : {false, true}) {
        AwaitRenderer r;
        r.settings.environment_amortised = true;  // as a game's frames
        r.settings.environment_beside = beside;
        (void)environment(r, kSky);
        for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame() && r.renderer->environment_shown() == 0 && r.renderer->sky_comes() && r.renderer->first_environment_comes() == beside);
        JAGE_CHECK(!same(probe(*r.renderer), whole));
        r.renderer->bind_skybox(kSky, rn::default_sky());
        r.renderer->finish_awaited_asset(kSky, true);
        // beside the frames the next one reads the probe
        for (int f = 0; f < (beside ? 2 : 1); ++f) JAGE_CHECK(r.frame());
        const std::uint32_t shown = r.renderer->environment_shown();
        std::printf("    beside %d: change %u shown %u after the sky came\n", beside, r.renderer->environment_change(), shown);
        JAGE_CHECK(shown != 0 && shown == r.renderer->environment_change() && !r.renderer->sky_comes() && !r.renderer->first_environment_comes());
        JAGE_CHECK(same(probe(*r.renderer), whole));
    }
    {
        // a sky that does not bind ends the wait
        AwaitRenderer r;
        r.settings.environment_amortised = true;
        (void)environment(r, kSky);
        JAGE_CHECK(r.frame() && r.renderer->environment_shown() == 0);
        r.renderer->finish_awaited_asset(kSky, false);
        JAGE_CHECK(r.frame() && r.renderer->environment_shown() != 0 && r.renderer->environment_shown() == r.renderer->environment_change() && !r.renderer->sky_comes());
    }
    {
        // a renderer that has a light keeps it until the sky is in
        AwaitRenderer r;
        r.settings.environment_amortised = true;
        const jage::ecs::Entity e = environment(r, 0);
        JAGE_CHECK(r.frame());
        const std::vector<float> before = probe(*r.renderer);
        const std::uint32_t change = r.renderer->environment_change();
        r.world.get<rn::Environment>(e)->skybox.id = kSky;
        for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame() && r.renderer->environment_change() == change && r.renderer->environment_shown() == change && r.renderer->sky_comes() && probe(*r.renderer) == before);
        r.renderer->bind_skybox(kSky, rn::default_sky());
        r.renderer->finish_awaited_asset(kSky, true);
        JAGE_CHECK(r.frame() && r.renderer->environment_change() == change + 1 && !r.renderer->sky_comes());
    }
}

// A streamer that opens beside the frames: until it is there an entity waits undrawn and nothing binds on a frame, then it gets every id.
JAGE_TEST(runtime, ids_named_before_the_streamer_is_open_wait_and_reach_it_once) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000003596ull, kMaterial = 0x5e1ea5e000003597ull;
    r.renderer->set_asset_awaiter({});
    r.renderer->set_await_assets(false);
    r.renderer->set_await_assets(true, true);
    const jage::ecs::Entity e = r.renderer_entity(kMesh, kMaterial);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame() && r.rows(e) == 0);
    JAGE_CHECK(r.rebinds.empty() && r.wanted.empty() && r.renderer->await_counts().pending == 2);
    const auto record = [&](std::span<const std::uint64_t> ids) { r.wanted.insert(r.wanted.end(), ids.begin(), ids.end()); };
    r.renderer->set_asset_awaiter(record);
    JAGE_CHECK(r.frame() && r.frame() && r.wanted.size() == 2);
    // another streamer takes over: what still waits is named again
    r.renderer->set_asset_awaiter({});
    r.renderer->set_await_assets(false);
    r.renderer->set_await_assets(true, true);
    r.renderer->set_asset_awaiter(record);
    JAGE_CHECK(r.frame() && r.wanted.size() == 4 && r.rebinds.empty());
    r.bind_test_mesh(kMesh);
    r.scene_material(kMaterial, "await/material-late", "await/texture-late");
    r.renderer->finish_awaited_asset(kMesh, true);
    r.renderer->finish_awaited_asset(kMaterial, true);
    JAGE_CHECK(r.frame() && r.rows(e) == 1 && r.renderer->asset_counts().rebound == 0 && r.renderer->await_counts().pending == 0);
}

// An unbound material on a bound mesh: the entity is not drawn with the default material while the material binds.
JAGE_TEST(runtime, an_unbound_material_on_a_bound_mesh_never_draws_the_default_material) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e00000157aull, kMaterial = 0x5e1ea5e00000157bull;
    r.bind_test_mesh(kMesh);
    const jage::ecs::Entity e = r.renderer_entity(kMesh, kMaterial);
    std::size_t default_frames = 0;
    for (int f = 0; f < 3; ++f) {
        JAGE_CHECK(r.frame());
        for (const rn::ExtractedInstance& x : r.renderer->extracted()) if (x.entity.id() == e.id() && x.material == r.renderer->materials().default_material()) ++default_frames;
    }
    std::printf("    frames drawn with the default material before the bind: %zu, rebound %llu\n", default_frames, static_cast<unsigned long long>(r.renderer->asset_counts().rebound));
    JAGE_CHECK(default_frames == 0);
    r.scene_material(kMaterial, "await/material-b", "await/texture-b");
    r.renderer->finish_awaited_asset(kMaterial, true);
    JAGE_CHECK(r.frame() && r.rows(e) == 1 && r.renderer->asset_counts().rebound == 0);
}

// A drawn entity whose mesh code changes keeps drawing its previous mesh every frame until the new one is bound, then switches.
JAGE_TEST(runtime, a_drawn_entity_whose_mesh_changes_keeps_its_previous_mesh_until_the_new_one_binds) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kOld = 0x5e1ea5e00000157cull, kNew = 0x5e1ea5e00000157dull, kMaterial = 0x5e1ea5e00000157eull;
    r.bind_test_mesh(kOld);
    r.scene_material(kMaterial, "await/material-c", "await/texture-c");
    const jage::ecs::Entity e = r.renderer_entity(kOld, kMaterial);
    JAGE_CHECK(r.frame() && r.rows(e) == 1);
    r.world.get<rn::MeshRenderer>(e)->mesh.id = kNew;
    std::size_t old_frames = 0, empty_frames = 0;
    for (int f = 0; f < 4; ++f) {
        r.world.get<jage::scene::Transform>(e)->position.x = static_cast<float>(f) * 0.1f;  // the chunk is rebuilt for its transform too
        std::uint64_t mesh = 0;
        JAGE_CHECK(r.frame());
        if (r.rows(e, &mesh) == 0) ++empty_frames;
        else if (mesh == kOld) ++old_frames;
    }
    std::printf("    after the swap: %zu frames with the previous mesh, %zu without the entity, rebound %llu\n", old_frames, empty_frames, static_cast<unsigned long long>(r.renderer->asset_counts().rebound));
    JAGE_CHECK(old_frames == 4 && empty_frames == 0 && r.renderer->asset_counts().rebound == 0);
    r.bind_test_mesh(kNew);
    r.renderer->finish_awaited_asset(kNew, true);
    std::uint64_t mesh = 0;
    JAGE_CHECK(r.frame() && r.rows(e, &mesh) == 1 && mesh == kNew && r.renderer->asset_counts().rebound == 0);
}

// Id 0, script-local ids and the run-time meshes and materials C++ makes pass untested: never awaited, never sent to the reader,
// drawn as before; the guarded copies hold no more after 1,000 rounds of a run-time mesh and material made and destroyed.
JAGE_TEST(runtime, id_0_script_local_and_run_time_ids_draw_as_before_and_nothing_grows) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    jage::scene::Project none;
    rn::StreamedAssets streamer(*r.renderer, none);
    r.renderer->set_asset_awaiter([&](std::span<const std::uint64_t> ids) { r.wanted.insert(r.wanted.end(), ids.begin(), ids.end()); streamer.want_assets(ids); });
    constexpr std::uint64_t kMaterial = 0x5e1ea5e00000157full;
    r.scene_material(kMaterial, "await/material-d", "await/texture-d");
    const std::uint64_t run_time_mesh = r.renderer->create_mesh("await-empty");  // a C++ run-time mesh without data
    JAGE_CHECK(!jage::core::is_script_local_id(run_time_mesh));
    const jage::ecs::Entity a = r.renderer_entity(run_time_mesh, kMaterial);
    const jage::ecs::Entity b = r.renderer_entity(jage::core::script_local_id(0x1578), 0);
    const jage::ecs::Entity c = r.renderer_entity(0, kMaterial);
    // a held entity's instance material made in C++ with id 0
    const jage::ecs::Entity held = r.renderer_entity(0, r.renderer->create_material("await-source", rn::RuntimeMaterial{}));
    r.renderer->hold_entity_group(r.world.id(), held.id(), 0x1578);
    const std::uint64_t instance = r.renderer->instance_material(r.world, held, 0);
    r.world.get<rn::MeshRenderer>(held)->material.id = instance;
    JAGE_CHECK(instance != 0 && !jage::core::is_script_local_id(instance));
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame());
    std::printf("    awaited %llu, wanted %zu, streamer requested %llu, rows %zu %zu %zu, IsVisualReady of the run-time mesh %d, Errors %zu\n",
                static_cast<unsigned long long>(r.renderer->await_counts().awaited), r.wanted.size(), static_cast<unsigned long long>(streamer.counters().requested),
                r.rows(a), r.rows(b), r.rows(c), r.renderer->assets_visual_ready(run_time_mesh, std::span<const std::uint64_t>(&instance, 1)) ? 1 : 0, r.errors.size());
    for (const std::string& m : r.errors) std::printf("    Error: %s\n", m.c_str());
    JAGE_CHECK(r.renderer->await_counts().awaited == 0 && r.wanted.empty());
    JAGE_CHECK(streamer.counters().requested == 0);
    JAGE_CHECK(r.rows(a) == 1 && r.rows(b) == 1 && r.rows(c) == 1 && r.errors.empty());
    JAGE_CHECK(r.renderer->assets_visual_ready(run_time_mesh, std::span<const std::uint64_t>(&instance, 1)));
    r.renderer->release_entity_group(0x1578);
    JAGE_CHECK(r.frame() && r.renderer->await_counts().awaited == 0);
    const rn::Renderer::AwaitCounts before = r.renderer->await_counts();
    const std::size_t passed_before = r.renderer->run_time_ids_passed();
    for (int round = 0; round < 1000; ++round) {
        const std::uint64_t m = r.renderer->create_mesh("await-round");
        const std::uint64_t mat = r.renderer->create_material("await-round", rn::RuntimeMaterial{});
        JAGE_CHECK(r.renderer->assets_visual_ready(m, std::span<const std::uint64_t>(&mat, 1)));
        JAGE_CHECK(r.renderer->destroy_mesh(m) && r.renderer->destroy_material(mat));
    }
    JAGE_CHECK(r.frame());
    const rn::Renderer::AwaitCounts after = r.renderer->await_counts();
    std::printf("    1,000 rounds: run-time ids passed %zu then %zu, await table %zu then %zu, guarded ids %zu then %zu, requested %llu\n", passed_before, r.renderer->run_time_ids_passed(),
                before.entries, after.entries, before.guarded, after.guarded, static_cast<unsigned long long>(streamer.counters().requested));
    JAGE_CHECK(r.renderer->run_time_ids_passed() == passed_before && after.entries == before.entries && after.guarded == before.guarded);
    JAGE_CHECK(streamer.counters().requested == 0);
}

// A mesh slot that names a material's id: the material binds, the mesh slot never has it; one read, one Error, never read again.
JAGE_TEST(runtime, a_mesh_slot_naming_a_material_id_is_read_once_and_ended) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMaterial = 0x5e1ea5e000001580ull, kOther = 0x5e1ea5e000001581ull;
    r.scene_material(kOther, "await/material-e", "await/texture-e");
    const jage::ecs::Entity e = r.renderer_entity(kMaterial, kOther);
    JAGE_CHECK(r.frame());
    r.scene_material(kMaterial, "await/material-f", "await/texture-f");  // the reader binds what the id is: a material
    r.renderer->finish_awaited_asset(kMaterial, true);
    for (int f = 0; f < 4; ++f) {
        r.world.get<jage::scene::Transform>(e)->position.y = static_cast<float>(f) * 0.1f;
        r.world.get<rn::MeshRenderer>(e)->mesh.id = kMaterial;  // written again: the renderer column moves
        JAGE_CHECK(r.frame());
    }
    const std::size_t reads = static_cast<std::size_t>(std::count(r.wanted.begin(), r.wanted.end(), kMaterial));
    const std::size_t named = static_cast<std::size_t>(std::count_if(r.errors.begin(), r.errors.end(), [](const std::string& m) { return m.find("5e1ea5e000001580") != std::string::npos; }));
    std::printf("    reads of the id %zu, Errors naming it %zu, rebinds asked %zu\n", reads, named, r.rebinds.size());
    JAGE_CHECK(reads == 1 && named == 1 && r.rebinds.empty());
    JAGE_CHECK(r.renderer->assets_visual_ready(kMaterial, {}));
}

// A failed read: the row is drawn and the frame start binds it once as before, a Warning; no second read.
JAGE_TEST(runtime, a_failed_read_draws_the_row_and_binds_it_once_at_the_frame_start) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000001582ull, kMaterial = 0x5e1ea5e000001583ull;
    r.scene_material(kMaterial, "await/material-g", "await/texture-g");
    const jage::ecs::Entity e = r.renderer_entity(kMesh, kMaterial);
    JAGE_CHECK(r.frame() && r.rows(e) == 0);
    r.renderer->finish_awaited_asset(kMesh, false);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame());
    const std::size_t reads = static_cast<std::size_t>(std::count(r.wanted.begin(), r.wanted.end(), kMesh));
    std::printf("    reads %zu, rebinds %zu, rebound %llu, Warnings %zu, Errors %zu, rows %zu\n", reads, r.rebinds.size(), static_cast<unsigned long long>(r.renderer->asset_counts().rebound), r.played_warnings(), r.errors.size(), r.rows(e));
    JAGE_CHECK(reads == 1 && r.rebinds.size() == 1 && r.renderer->asset_counts().rebound == 1 && r.played_warnings() == 1 && r.errors.empty() && r.rows(e) == 1);
    // the bind at the frame start fails as well: one Error naming the id
    constexpr std::uint64_t kBroken = 0x5e1ea5e000001584ull;
    r.rebind_binds = false;
    r.world.get<rn::MeshRenderer>(e)->mesh.id = kBroken;
    JAGE_CHECK(r.frame());
    r.renderer->finish_awaited_asset(kBroken, false);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.frame());
    const std::size_t named = static_cast<std::size_t>(std::count_if(r.errors.begin(), r.errors.end(), [](const std::string& m) { return m.find("5e1ea5e000001584") != std::string::npos; }));
    std::printf("    a read and a bind that both fail: Errors naming it %zu\n", named);
    JAGE_CHECK(named == 1);
}

// An entity built disabled with unbound ids and enabled three frames after: its ids were bound meanwhile, nothing on a frame of play.
JAGE_TEST(runtime, an_entity_built_disabled_and_enabled_later_binds_nothing_on_a_frame) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000001585ull, kMaterial = 0x5e1ea5e000001586ull;
    const jage::ecs::Entity e = r.renderer_entity(kMesh, kMaterial);
    r.world.set_enabled(e, false);
    JAGE_CHECK(r.frame());
    // the streamer binds what it was asked for
    if (std::count(r.wanted.begin(), r.wanted.end(), kMesh) != 0) { r.bind_test_mesh(kMesh); r.renderer->finish_awaited_asset(kMesh, true); }
    if (std::count(r.wanted.begin(), r.wanted.end(), kMaterial) != 0) { r.scene_material(kMaterial, "await/material-h", "await/texture-h"); r.renderer->finish_awaited_asset(kMaterial, true); }
    JAGE_CHECK(r.frame() && r.frame());
    r.world.set_enabled(e, true);
    JAGE_CHECK(r.frame() && r.frame());
    std::printf("    wanted while disabled %zu, rebound %llu, rows %zu\n", r.wanted.size(), static_cast<unsigned long long>(r.renderer->asset_counts().rebound), r.rows(e));
    JAGE_CHECK(r.wanted.size() == 2 && r.renderer->asset_counts().rebound == 0 && r.rows(e) == 1);
}

// IsVisualReady of a disabled entity with unbound ids: the ids it names are handed to the awaiter, so it becomes ready unshown.
JAGE_TEST(runtime, a_disabled_entity_with_unbound_ids_becomes_ready_without_being_enabled) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000001587ull, kMaterial = 0x5e1ea5e000001588ull;
    const std::uint64_t materials[1] = {kMaterial};
    // a world no frame draws: only IsVisualReady sees the ids
    JAGE_CHECK(!r.renderer->assets_visual_ready(kMesh, materials));
    JAGE_CHECK(r.frame());
    std::printf("    wanted after IsVisualReady and one frame: %zu\n", r.wanted.size());
    JAGE_CHECK(r.wanted.size() == 2);
    r.bind_test_mesh(kMesh);
    r.scene_material(kMaterial, "await/material-i", "await/texture-i");
    r.renderer->finish_awaited_asset(kMesh, true);
    r.renderer->finish_awaited_asset(kMaterial, true);
    JAGE_CHECK(r.frame() && r.renderer->assets_visual_ready(kMesh, materials));
}

// A texture file's sampler state is its own: the material binding records it, and an instance copy records the same sampler.
JAGE_TEST(runtime, an_instance_copy_samples_a_texture_file_with_the_files_sampler_state) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir_tmp_4("runtime-texture-file-sampler", false);
    const std::string& dir = dir_tmp_4.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "TextureFileSampler", error));
    jage::assets::TextureFile ramp;
    ramp.width = 4; ramp.height = 1;
    for (std::uint8_t i = 0; i < 4; ++i) ramp.rgba8.insert(ramp.rgba8.end(), {static_cast<std::uint8_t>(i * 80), 0, 0, 255});
    ramp.sampler.filter = jage::assets::TextureFilter::Point;
    ramp.sampler.wrap_u = ramp.sampler.wrap_v = jage::assets::TextureWrap::Clamp;
    ramp.sampler.aniso = 2; ramp.sampler.mip_bias = 0.5f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::assets::serialize_texture_file(ramp, bytes, error) && p::create_directories(p::join(dir, "assets/textures")) && p::write_file(p::join(dir, "assets/textures/ramp.texture"), bytes));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/materials")) && p::write_text(p::join(dir, "assets/materials/glow.material.json"), R"({"format": "jage-material", "version": 2, "name": "glow", "shader": "Unlit", "textures": {"_BaseMap": "textures/ramp.texture"}})"));
    std::uint64_t material = 0;
    {
        jage::assets::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec = db.find_path("materials/glow.material.json");
        JAGE_CHECK(rec != nullptr && db.save());
        if (rec != nullptr) material = rec->id.value;
    }
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    {
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(material));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
        jage::scene::Document doc;
        doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        JAGE_CHECK(rn::bind_project_assets(renderer, project, doc, error));
        // the store keeps the file's state for every later recording, no import settings beside the file
        JAGE_CHECK(renderer.textures().sampler_settings("textures/ramp.texture") == ramp.sampler);
        jage::ecs::World world;
        const jage::ecs::Entity e = spawn(world, {0, 0, -4}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
        world.get<rn::MeshRenderer>(e)->material.id = material;
        const std::uint64_t copy = renderer.instance_material(world, e);
        renderer.sync_runtime_assets();
        const rn::GpuMaterial* source = renderer.materials().record(renderer.bound_material(material));
        const rn::GpuMaterial* copied = renderer.materials().record(renderer.bound_material(copy));
        JAGE_CHECK(copy != 0 && copy != material && source != nullptr && copied != nullptr);
        if (source != nullptr && copied != nullptr) {
            std::printf("    sampler of the asset material %u, of its instance copy %u\n", source->sampler, copied->sampler);
            JAGE_CHECK(copied->sampler == source->sampler && source->sampler != renderer.textures().material_sampler(jage::assets::SamplerSettings{}));
        }
    }
    (void)p::remove_directory(dir);
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_camera_moves_detail_between_bound_materials_and_keeps_their_indices) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    r.settings.width = r.settings.height = 128;
    const auto camera = spawn(r.world, {0, 0, 0}, {0, 0, 0, 1}, jage::ecs::type_id<rn::Camera>());
    r.world.get<rn::Camera>(camera)->far_plane = 500;
    JAGE_CHECK(r.world.add(camera, jage::ecs::type_id<rn::TextureStreaming>()));
    auto* policy = r.world.get<rn::TextureStreaming>(camera);
    if (!policy) { JAGE_CHECK(false); return; }
    policy->budget_mib = 1;
    policy->keep_frames = 2;
    auto& t = r.renderer->textures();
    std::vector<jage::assets::Image> levels;
    for (std::uint32_t size = 128; size > 0; size /= 2) {
        jage::assets::Image m;
        m.width = m.height = size;
        m.pixels.assign(static_cast<std::size_t>(size) * size * 4, std::uint8_t{210});
        levels.push_back(std::move(m));
    }
    r.renderer->bind_mesh(310, r.renderer->meshes().add_primitive("mip/cube", rn::make_cube(2)));
    const auto bind = [&](const std::string& key, std::uint64_t id, float z) {
        rn::GpuMaterial mat{};
        mat.base_map = t.add_mips(key, levels);
        r.renderer->bind_material(id, r.renderer->materials().add(key, mat, "Unlit", false, false));
        const auto cube = spawn(r.world, {0, 0, z}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
        r.world.get<rn::MeshRenderer>(cube)->mesh.id = 310;
        r.world.get<rn::MeshRenderer>(cube)->material.id = id;
        return mat.base_map;
    };
    auto& materials = r.renderer->materials();
    const auto removed = materials.add("mip/removed", {}, "Unlit", false, false);
    JAGE_CHECK(materials.remove("mip/removed"));
    const auto a = bind("mip/a", 311, -2.5f), b = bind("mip/b", 312, -240.0f);
    const auto current = materials.find("mip/a");
    JAGE_CHECK(current != removed && rn::MaterialStore::gpu_index(current) == rn::MaterialStore::gpu_index(removed));
    JAGE_CHECK(materials.texture_sources(removed).empty());
    JAGE_CHECK(!materials.texture_sources(current).empty());
    JAGE_CHECK(a != 0 && b != 0 && a != b);
    // the frames count the steps of a change, not the time its file jobs take
    const auto settle = [&] { t.wait_mip_writes(); t.wait_mip_limit(); };
    const auto check = [&](const char* near_key, const char* far_key) {
        for (int i = 0; i < 32; ++i) {
            JAGE_CHECK(r.frame());
            settle();
            if (t.mip_count(near_key) == 8 && t.mip_count(far_key) <= 4) break;
        }
        std::printf("    camera mips %s %u, %s %u\n", near_key, t.mip_count(near_key), far_key, t.mip_count(far_key));
        JAGE_CHECK(t.mip_count(near_key) == 8 && t.mip_count(far_key) >= 3 && t.mip_count(far_key) <= 4);
        JAGE_CHECK(t.find("mip/a") == a && t.find("mip/b") == b);
    };
    check("mip/a", "mip/b");
    r.world.get<jage::scene::Transform>(camera)->position.z = -237.5f;
    JAGE_CHECK(r.frame());
    JAGE_CHECK(t.mip_count("mip/a") == 8);
    check("mip/b", "mip/a");
    JAGE_CHECK(t.streaming_stats().chains == 2);
    JAGE_CHECK(t.streaming_stats().resident_bytes < t.streaming_stats().full_bytes);
    // Each half of the screen has its own camera and budget. Both cubes stay sharp.
    r.settings.width = 256;
    r.world.get<rn::Camera>(camera)->viewport = {0.5f, 0, 0.5f, 1};
    const auto second = spawn(r.world, {0, 0, 0}, {0, 0, 0, 1}, jage::ecs::type_id<rn::Camera>());
    JAGE_CHECK(r.world.add(second, jage::ecs::type_id<rn::TextureStreaming>()));
    r.world.get<rn::Camera>(second)->viewport = {0, 0, 0.5f, 1};
    r.world.get<rn::Camera>(second)->priority = -1;
    r.world.get<rn::TextureStreaming>(second)->budget_mib = 1;
    for (int i = 0; i < 32; ++i) {
        JAGE_CHECK(r.frame());
        settle();
        if (!t.streaming_stats().pending) break;
    }
    JAGE_CHECK(t.streaming_stats().budget_bytes == (2u << 20) && t.mip_count("mip/a") == 8 && t.mip_count("mip/b") == 8);
    JAGE_CHECK(t.find("mip/a") == a && t.find("mip/b") == b);
    r.world.get<rn::TextureStreaming>(second)->budget_mib = 0;
    r.world.get<rn::TextureStreaming>(camera)->budget_mib = 0;
    for (int i = 0; i < 32 && t.streaming_active(); ++i) { JAGE_CHECK(r.frame()); settle(); }
    JAGE_CHECK(!t.streaming_active() && t.mip_count("mip/a") == 8 && t.mip_count("mip/b") == 8);
}

JAGE_TEST(runtime, streamed_chains_share_a_budget_across_aliases_and_yield_to_a_quality_change) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    auto& t = r.renderer->textures();
    std::vector<jage::assets::Image> levels;
    for (std::uint32_t size = 64; size > 0; size /= 2) {
        auto& m = levels.emplace_back();
        m.width = m.height = size;
        m.pixels.assign(static_cast<std::size_t>(size) * size * 4, std::uint8_t{37});
    }
    const auto b = t.add_streamed_mips("budget/b", levels);
    const auto a = t.add_streamed_mips("budget/a", levels);
    const auto fixed = t.add_mips("budget/fixed", levels, jage::rhi::BindlessResidency::Global);
    JAGE_CHECK(a && b && fixed && t.add_alias("budget/alias", "budget/a"));
    JAGE_CHECK(t.mip_count("budget/a") == 3 && t.mip_count("budget/b") == 3);
    const auto apply = [&](std::uint32_t limit) {
        t.stage_mip_limit(limit);
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_read());
        r.renderer->submit_texture_uploads();
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_ready());
        (void)t.commit_mip_limit();
    };
    constexpr std::uint64_t budget = 21844 + 84;
    const auto settle = [&](std::uint32_t pixels, std::uint8_t first = 255, std::uint8_t second = 255) {
        const rn::TextureStore::MipDemand demands[] = {{b, 64, second}, {a, 0}, {fixed, 0}, {t.find("budget/alias"), pixels, first}};
        for (int i = 0; i < 32; ++i) {
            t.stream_mips(demands, budget, 0);
            t.wait_mip_limit();
            r.renderer->submit_texture_uploads();
            t.wait_mip_limit();
            const auto stats = t.streaming_stats();
            JAGE_CHECK(stats.chains == 2 && stats.minimum_bytes == 168 && stats.resident_bytes <= budget);
            if (!stats.pending) return;
        }
        JAGE_CHECK(false);
    };
    const rn::TextureStore::MipDemand hidden[] = {{b, 0}, {a, 0}};
    t.stream_mips(hidden, budget, 0);
    t.stream_mips(hidden, budget, 0);
    JAGE_CHECK(t.streaming_stats().chains == 2 && t.streaming_stats().resident_bytes == 168);
    JAGE_CHECK(t.streaming_stats().full_bytes == 43688 && t.staged_mip_chains() == 0);
    const rn::TextureStore::MipDemand initial[] = {{a, 64}, {b, 64}};
    t.stream_mips(initial, budget, 0);
    apply(0);
    settle(64);
    JAGE_CHECK(t.mip_count("budget/alias") == 6 && t.mip_count("budget/b") == 6);
    JAGE_CHECK(t.streaming_stats().resident_bytes == 2 * 5460);
    settle(64, 255, 190);
    JAGE_CHECK(t.mip_count("budget/alias") == 7 && t.mip_count("budget/b") == 3);
    JAGE_CHECK(t.mip_count("budget/fixed") == 7 && t.streaming_stats().resident_bytes == budget);
    settle(64, 40, 190);
    JAGE_CHECK(t.mip_count("budget/a") == 3 && t.mip_count("budget/b") == 7);
    JAGE_CHECK(t.streaming_stats().visible_changes == 0);
    const rn::TextureStore::MipDemand guard[] = {{b, 64}, {a, 64, 190}};
    t.stream_mips(guard, budget + 4096, 0);
    JAGE_CHECK(t.streaming_stats().pending == 0 && t.staged_mip_chains() == 0);
    apply(2);
    settle(0);
    JAGE_CHECK(t.mip_count("budget/b") == 5 && t.find("budget/b") == b);
    JAGE_CHECK(t.remove("budget/b"));
    t.stream_mips({}, budget, 0);
    JAGE_CHECK(t.streaming_stats().chains == 1 && t.streaming_stats().resident_bytes == 84);
    t.stream_mips({}, 0, 0);
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_read());
    r.renderer->submit_texture_uploads();
    t.wait_mip_limit();
    t.stream_mips({}, 0, 0);
    JAGE_CHECK(!t.streaming_active() && t.mip_count("budget/a") == 5);
    t.stream_mips(initial, 84, 0);
    JAGE_CHECK(t.staged_mip_chains() == 1 && !t.streaming_upload());
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_read() && t.streaming_upload());
    t.stream_mips({}, 0, 0);
    JAGE_CHECK(!t.streaming_upload() && t.staged_mip_chains() == 0);
    r.renderer->submit_texture_uploads();
    t.wait_mip_limit();
    t.stream_mips({}, 0, 0);
    JAGE_CHECK(!t.streaming_active() && t.staged_mip_chains() == 0 && t.mip_count("budget/a") == 5);
}

// A cutout whose alpha is a texture of its own, smaller or larger than the colour: on every frame of a load, a cut budget, a guard band and the
// way back, the alpha's top level is as fine as the colour's, or its own top.
JAGE_TEST(runtime, a_streamed_cutouts_alpha_is_never_coarser_than_its_colour) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    auto& t = r.renderer->textures();
    const auto chain = [](std::uint32_t size) {
        std::vector<jage::assets::Image> levels;
        for (; size > 0; size /= 2) {
            auto& m = levels.emplace_back();
            m.width = m.height = size;
            m.pixels.assign(static_cast<std::size_t>(size) * size * 4, std::uint8_t{90});
        }
        return levels;
    };
    const struct { const char* name; std::uint32_t colour, mask; } pairs[] = {{"a smaller alpha", 128, 64}, {"a larger alpha", 64, 128}};
    for (const auto& pair : pairs) {
        // the colour's key sorts first, so nothing but the rule puts the alpha before it
        const std::string colour_key = std::string("cut/") + pair.name + "/a", mask_key = std::string("cut/") + pair.name + "/b";
        const auto colour = t.add_streamed_mips(colour_key, chain(pair.colour)), mask = t.add_streamed_mips(mask_key, chain(pair.mask));
        JAGE_CHECK(colour && mask);
        const auto side = [&](const std::string& key) { return 1u << (t.mip_count(key) - 1); };
        const auto run = [&](const char* step, std::uint32_t pixels, std::uint8_t priority, std::uint64_t budget, std::uint32_t want_colour, std::uint32_t want_mask) {
            const rn::TextureStore::MipDemand demands[] = {{colour, pixels, priority, mask}, {mask, pixels, priority}};
            const auto streamed = budget != 0 ? std::span<const rn::TextureStore::MipDemand>(demands) : std::span<const rn::TextureStore::MipDemand>{};
            std::uint32_t coarser = 0, frames = 0;
            // a new chain first writes its left-out levels to their files: a frame in which none moves gives that job time and is not counted
            for (std::uint32_t idle = 0; frames < 64 && idle < 10000;) {
                t.stream_mips(streamed, budget, 0);
                t.wait_mip_limit();
                r.renderer->submit_texture_uploads();
                t.wait_mip_limit();
                coarser += side(mask_key) < std::min(pair.mask, side(colour_key)) ? 1u : 0u;
                if (!t.streaming_stats().pending) break;
                if (t.staged_mip_chains() != 0) { ++frames; continue; }
                ++idle;
                jage::platform::sleep_ns(1'000'000);
            }
            std::printf("    %s, %s: the colour ends at %u, the alpha at %u, the alpha was the coarser one on %u of %u frames\n", pair.name, step, side(colour_key), side(mask_key), coarser, frames + 1);
            JAGE_CHECK(coarser == 0 && !t.streaming_stats().pending && side(colour_key) == want_colour && side(mask_key) == want_mask);
        };
        constexpr std::uint64_t kRoom = 1u << 20;
        run("a load", 128, 255, kRoom, pair.colour, pair.mask);
        // room for two chains of 64 texels a side
        run("a cut budget", 128, 255, 44000, pair.colour < pair.mask ? 32u : 64u, 64);
        run("the budget back", 128, 255, kRoom, pair.colour, pair.mask);
        run("out of sight", 0, 0, kRoom, 4, 4);
        // the guard band loads whole or not at all: room for the smaller chain alone
        run("a guard band", 128, 190, 30000, 4u, pair.colour < pair.mask ? 4u : 64u);
        run("the streaming off", 0, 0, 0, pair.colour, pair.mask);
        JAGE_CHECK(!t.streaming_active() && t.remove(colour_key) && t.remove(mask_key));
    }
    // the materials name their alpha: the base map of a clipped library material, none of an opaque one
    const auto base = t.add_streamed_mips("cut/base", chain(16)), normal = t.add_streamed_mips("cut/normal", chain(16));
    auto& materials = r.renderer->materials();
    rn::GpuMaterial m{};
    m.base_map = base;
    m.bump_map = normal;
    std::vector<std::uint32_t> cut;
    materials.cutout_sources(materials.add("cut/opaque", m, "Lit", false, false), cut);
    JAGE_CHECK(cut.empty());
    m.flags |= rn::kAlphaClip;
    materials.cutout_sources(materials.add("cut/clipped", m, "Lit", false, false), cut);
    JAGE_CHECK(cut == std::vector<std::uint32_t>{base});
}

// The texture mip limit (key textures.mip_limit): a chain bound under it starts at a lower mip, a texture bound before keeps its size, a top of 4 texels stays.
JAGE_TEST(runtime, the_mip_limit_leaves_out_the_top_mips_at_bind) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const auto chain = [](std::uint32_t size) {
        std::vector<jage::assets::Image> mips;
        for (std::uint32_t s = size; s >= 1; s /= 2) {
            jage::assets::Image m;
            m.width = m.height = s;
            m.pixels.assign(static_cast<std::size_t>(s) * s * 4, static_cast<std::uint8_t>(mips.size() * 40));
            mips.push_back(std::move(m));
        }
        return mips;
    };
    rn::TextureStore& t = renderer.textures();
    const std::uint64_t engine_bytes = t.image_bytes();
    JAGE_CHECK(t.add_mips("full", chain(64)) != 0 && t.size("full")[0] == 64 && t.mip_count("full") == 7);
    const std::uint64_t full = t.image_bytes() - engine_bytes;
    t.set_mip_limit(1);
    JAGE_CHECK(t.add_mips("limited", chain(64)) != 0 && t.size("limited")[0] == 64 && t.mip_count("limited") == 6);  // the size is the chain's
    const std::uint64_t limited = t.image_bytes() - engine_bytes - full;
    std::printf("mip limit 1: %llu of %llu bytes\n", static_cast<unsigned long long>(limited), static_cast<unsigned long long>(full));
    JAGE_CHECK(full == 21844 && limited == full - 64 * 64 * 4 && limited * 10 <= full * 3);
    JAGE_CHECK(t.size("full")[0] == 64);
    t.set_mip_limit(rn::kTextureMipLimitMax);
    JAGE_CHECK(t.add_mips("small", chain(8)) != 0 && t.size("small")[0] == 8 && t.mip_count("small") == 3);
    JAGE_CHECK(t.add_mips("deep", chain(64)) != 0 && t.mip_count("deep") == 3);
    JAGE_CHECK(t.remove("limited") && t.remove("small") && t.remove("deep") && t.image_bytes() - engine_bytes == full);
    // a census run holds the coarsest levels alone, whatever limit a tier sets, and keeps none of the others on disk
    t.set_mip_limit(0);
    t.set_coarsest_only(true);
    const std::uint64_t spilled = t.mip_limit_stats().spilled_bytes;
    JAGE_CHECK(t.add_mips("census", chain(1024)) != 0 && t.size("census")[0] == 1024 && t.mip_count("census") == 3);
    t.stage_mip_limit(1);
    JAGE_CHECK(t.staged_mip_chains() == 0 && t.mip_count("census") == 3 && t.mip_limit_stats().spilled_bytes == spilled);
    JAGE_CHECK(t.image_bytes() - engine_bytes - full == (16 + 4 + 1) * 4);
}

// A running game's limit: bound chains are rebound in place, their memory freed, and the levels come back byte for byte.
JAGE_TEST(runtime, a_running_mip_limit_rebinds_bound_chains_in_place_and_brings_their_levels_back) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    // every texel names its level, position and layer, so a level copied to the wrong place shows
    const auto chain = [](std::uint32_t size, std::uint8_t layer) {
        std::vector<jage::assets::Image> mips;
        for (std::uint32_t s = size, m = 0; s >= 1; s /= 2, ++m) {
            jage::assets::Image img;
            img.width = img.height = s;
            img.pixels.resize(static_cast<std::size_t>(s) * s * 4);
            for (std::size_t i = 0; i < img.pixels.size(); ++i) img.pixels[i] = static_cast<std::uint8_t>(i * 7 + m * 40 + layer * 3);
            mips.push_back(std::move(img));
        }
        return mips;
    };
    const auto blob = [&](std::uint8_t layer) {
        jage::assets::TextureBlob b;
        b.width = b.height = 32;
        for (jage::assets::Image& m : chain(32, layer)) b.mips.push_back(jage::assets::TextureMip{m.width, m.height, std::move(m.pixels)});
        return b;
    };
    // level `mip` of layer `layer` as tightly packed rows: RGBA8 texels, or BC7 blocks of 16 bytes
    const auto level = [&](jage::rhi::TextureHandle tex, std::uint32_t mip, std::uint32_t layer, std::uint32_t size, bool bc7 = false) {
        const std::uint32_t row_bytes = bc7 ? size / 4 * 16 : size * 4, rows = bc7 ? size / 4 : size;
        const std::uint32_t pitch = jage::rhi::texture_copy_pitch(row_bytes);
        jage::rhi::BufferDesc rb;
        rb.size = static_cast<std::uint64_t>(pitch) * rows;
        rb.memory = jage::rhi::MemoryKind::Readback;
        rb.usage = jage::rhi::BufferUsage::CopyDest;
        const jage::rhi::BufferHandle buf = dev->create_buffer(rb);
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "mip-level-readback");
        cl->begin();
        const jage::rhi::TextureBarrier to_copy[] = {{tex, jage::rhi::ResourceState::ShaderRead, jage::rhi::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        jage::rhi::TextureRegion region;
        region.mip = mip;
        region.layer = layer;
        cl->copy_texture_to_buffer(tex, region, buf, 0, pitch);
        const jage::rhi::TextureBarrier back[] = {{tex, jage::rhi::ResourceState::CopySource, jage::rhi::ResourceState::ShaderRead}};
        cl->barrier(back, {});
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        const auto* p = static_cast<const std::uint8_t*>(dev->map(buf));
        std::vector<std::uint8_t> out;
        for (std::uint32_t y = 0; y < rows; ++y) out.insert(out.end(), p + static_cast<std::size_t>(y) * pitch, p + static_cast<std::size_t>(y) * pitch + row_bytes);
        dev->destroy(buf);
        return out;
    };
    const auto apply = [&](std::uint32_t limit) {
        rn::TextureStore& t = renderer.textures();
        t.stage_mip_limit(limit);
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_read());
        renderer.submit_texture_uploads();
        t.wait_mip_limit();
        JAGE_CHECK(t.mip_limit_ready());
        return t.commit_mip_limit();
    };
    // block-compressed levels are opaque bytes to the copies: any 16 bytes are a BC7 block
    jage::assets::TextureBlob bc;
    bc.format = jage::rhi::Format::BC7Unorm;
    bc.width = bc.height = 32;
    for (std::uint32_t s = 32; s >= 4; s /= 2) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(s / 4) * (s / 4) * 16);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(i * 13 + s);
        bc.mips.push_back(jage::assets::TextureMip{s, s, std::move(bytes)});
    }
    const bool native_bc = dev->supports_format(jage::rhi::Format::BC7Unorm, jage::rhi::TextureUsage::Sampled);
    rn::TextureStore& t = renderer.textures();
    const std::array<jage::assets::TextureBlob, 2> layers{blob(1), blob(2)};
    const std::uint64_t engine_bytes = t.image_bytes(), bc_full = native_bc ? 1024 + 256 + 64 + 16 : 0, bc_cut = native_bc ? 1024 + 256 : 0;
    JAGE_CHECK(!native_bc || t.add_encoded_array("bc", std::span<const jage::assets::TextureBlob>(&bc, 1)) != 0);
    JAGE_CHECK(t.add_mips("tex", chain(64, 0)) != 0 && t.add_encoded_array("arr", layers) != 0);
    const std::uint32_t tex_index = t.find("tex"), arr_index = t.find("arr");
    const jage::rhi::TextureHandle bound = t.texture("tex");
    const std::uint64_t high = t.image_bytes() - engine_bytes;
    // high to low: the store's bytes fall to a fresh low start's, each texture keeps its index and reads the levels it kept
    JAGE_CHECK(apply(2) == (native_bc ? 3u : 2u));
    JAGE_CHECK(!native_bc || (t.mip_count("bc") == 2 && level(t.texture("bc"), 0, 0, 8, true) == bc.mips[2].bytes));
    JAGE_CHECK(t.find("tex") == tex_index && t.find("arr") == arr_index && !(t.texture("tex") == bound));
    JAGE_CHECK(t.mip_count("tex") == 5 && t.mip_count("arr") == 4 && t.size("tex")[0] == 64);
    const std::uint64_t low = t.image_bytes() - engine_bytes;
    JAGE_CHECK(level(t.texture("tex"), 0, 0, 16) == chain(64, 0)[2].pixels && level(t.texture("arr"), 1, 1, 4) == chain(32, 2)[3].pixels);
    t.set_mip_limit(2);
    JAGE_CHECK(t.add_mips("fresh", chain(64, 0)) != 0);
    const std::uint64_t fresh_low = t.image_bytes() - engine_bytes - low;
    std::printf("bound chains: %llu bytes at limit 0, %llu at limit 2, a fresh texture at 2 %llu\n", static_cast<unsigned long long>(high), static_cast<unsigned long long>(low), static_cast<unsigned long long>(fresh_low));
    JAGE_CHECK(low < high && low == high - (64 * 64 + 32 * 32) * 4 - 2 * (32 * 32 + 16 * 16) * 4 - bc_cut && high == 32764 + bc_full);
    JAGE_CHECK(t.mip_limit_stats().read_back_bytes == (64 * 64 + 32 * 32) * 4 + 2 * (32 * 32 + 16 * 16) * 4 + bc_cut);
    t.wait_mip_writes();
    JAGE_CHECK(t.mip_limit_stats().spilled_bytes == t.mip_limit_stats().read_back_bytes + (64 * 64 + 32 * 32) * 4);
    // low to high, asked twice before its levels are read: the read-back levels and the fresh texture's left-out ones come back from their files
    t.stage_mip_limit(0);
    JAGE_CHECK(apply(0) == (native_bc ? 4u : 3u));
    JAGE_CHECK(!native_bc || (t.mip_count("bc") == 4 && level(t.texture("bc"), 0, 0, 32, true) == bc.mips[0].bytes && level(t.texture("bc"), 1, 0, 16, true) == bc.mips[1].bytes));
    JAGE_CHECK(t.find("tex") == tex_index && t.mip_count("tex") == 7 && t.mip_count("fresh") == 7);
    JAGE_CHECK(t.image_bytes() - engine_bytes == high + 21844);
    JAGE_CHECK(level(t.texture("tex"), 0, 0, 64) == chain(64, 0)[0].pixels && level(t.texture("fresh"), 1, 0, 32) == chain(64, 0)[1].pixels);
    JAGE_CHECK(level(t.texture("arr"), 0, 1, 32) == chain(32, 2)[0].pixels);
    // the same limit again stages nothing; a limit asked twice before its commit rebinds once
    JAGE_CHECK(apply(0) == 0);
    t.stage_mip_limit(1);
    JAGE_CHECK(apply(2) == (native_bc ? 4u : 3u) && t.mip_count("tex") == 5);
    JAGE_CHECK(t.remove("tex") && t.remove("arr") && t.remove("fresh") && (!native_bc || t.remove("bc")) && t.image_bytes() == engine_bytes);
    // A queued read belongs to its chain, even if a replacement takes the same key.
    t.set_mip_limit(0);
    const auto old = t.add_streamed_mips("cold", chain(64, 1));
    t.wait_mip_writes();
    const rn::TextureStore::MipDemand pending[] = {{old, 64}};
    t.stream_mips(pending, 65536, 0);
    const auto buffers = t.region_stats().buffers;
    JAGE_CHECK(t.staged_mip_chains() == 1 && t.remove("cold"));
    const auto images = chain(64, 2);
    const auto current = t.add_streamed_mips("cold", images);
    t.wait_mip_writes();
    t.wait_mip_limit();
    const rn::TextureStore::MipDemand demand[] = {{current, 64}};
    t.stream_mips(demand, 65536, 0);
    JAGE_CHECK(t.mip_count("cold") == 3 && t.region_stats().buffers == buffers);
    t.wait_mip_limit();
    JAGE_CHECK(t.mip_limit_read());
    renderer.submit_texture_uploads();
    t.wait_mip_limit();
    t.stream_mips(demand, 65536, 0);
    JAGE_CHECK(t.mip_count("cold") == 7 && t.streaming_stats().rebound == 1);
    for (std::uint32_t m = 0; m < 7; ++m)
        JAGE_CHECK(level(t.texture("cold"), m, 0, 64u >> m) == images[m].pixels);
}

JAGE_TEST(runtime, runtime_texture_encodes_baseline_jpeg_deterministically_and_decodes_back) {
    auto check_case = [](std::uint32_t w, std::uint32_t h, int quality, int max_err, bool high_contrast, std::string* sha_out) {
        rn::RuntimeTexture t(w, h, rn::TextureFormat::RGBA8, false);
        std::vector<std::uint8_t> src(static_cast<std::size_t>(w) * h * 4u, 255u);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                std::uint8_t r = 0, g = 0, b = 0;
                if (high_contrast) {
                    const bool white = ((x + y) & 1u) == 0u;
                    r = white ? 255u : 0u;
                    g = white ? 255u : 0u;
                    b = white ? 255u : 0u;
                } else {
                    r = w > 1 ? static_cast<std::uint8_t>((x * 255u) / (w - 1)) : 180u;
                    g = h > 1 ? static_cast<std::uint8_t>((y * 255u) / (h - 1)) : 90u;
                    b = static_cast<std::uint8_t>(24u + ((w > 1 ? (x * 96u) / (w - 1) : 48u) + (h > 1 ? (y * 96u) / (h - 1) : 48u)));
                }
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                src[idx] = r; src[idx + 1] = g; src[idx + 2] = b; src[idx + 3] = 255u;
                t.set_pixel(x, y, {r / 255.0f, g / 255.0f, b / 255.0f, 1.0f});
            }
        }
        const std::vector<std::uint8_t> jpg = t.encode_jpeg(quality);
        const std::vector<std::uint8_t> again = t.encode_jpeg(quality);
        JAGE_CHECK(jpg == again && jpg.size() > 32);
        JAGE_CHECK(jpg[0] == 0xFF && jpg[1] == 0xD8 && jpg[jpg.size() - 2] == 0xFF && jpg.back() == 0xD9);
        if (sha_out != nullptr) *sha_out = jage::core::sha256(jpg).hex();
        jage::assets::Image decoded;
        std::string error;
        JAGE_CHECK(jage::assets::decode_jpeg(jpg, decoded, error) && decoded.width == w && decoded.height == h);
        int worst = 0;
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint8_t* got = pixel(decoded.pixels, w, x, y);
                const std::uint8_t* exp = pixel(src, w, x, y);
                for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(got[c]) - static_cast<int>(exp[c])));
            }
        }
        if (worst > max_err) std::printf("    jpeg %ux%u q=%d worst=%d (max=%d)\n", w, h, quality, worst, max_err);
        JAGE_CHECK(worst <= max_err);
        return jpg;
    };
    (void)check_case(1, 1, 92, 4, false, nullptr);
    (void)check_case(7, 5, 92, 18, false, nullptr);
    (void)check_case(8, 8, 92, 18, false, nullptr);
    std::string sha_17x33;
    const std::vector<std::uint8_t> q92 = check_case(17, 33, 92, 20, false, &sha_17x33);
    const std::vector<std::uint8_t> q1 = check_case(17, 33, 1, 160, false, nullptr);
    const std::vector<std::uint8_t> q30 = check_case(17, 33, 30, 55, false, nullptr);
    const std::vector<std::uint8_t> q100 = check_case(17, 33, 100, 6, false, nullptr);
    JAGE_CHECK(q100.size() > q92.size() && q92.size() > q30.size() && q30.size() > q1.size());
    // high-contrast checkerboard at q=100 exercises 0xFF 0x00 byte stuffing in the entropy stream
    const std::vector<std::uint8_t> stuffed = check_case(17, 9, 100, 12, true, nullptr);
    bool has_stuff = false;
    for (std::size_t i = 2; i + 2 < stuffed.size(); ++i)
        if (stuffed[i] == 0xFF && stuffed[i + 1] == 0x00) { has_stuff = true; break; }
    JAGE_CHECK(has_stuff);
    JAGE_CHECK(sha_17x33 == "455bf9f34fe8f347157f95a2ec1dbc8b915de08799e09eefaf2df4472e77aa00");
    rn::RuntimeTexture empty;
    JAGE_CHECK(empty.encode_jpeg(75).empty());
}

// A volume profile's textures from 16-bit and float files: lens dirt and grain take 8 bits as the UI's images, a float one is refused by
// name; the colour lookup takes a 16-bit file as half floats
JAGE_TEST(runtime, volume_textures_from_sixteen_bit_files_bind_and_a_float_dirt_is_refused_by_name) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir_tmp_5("runtime-volume-textures", false);
    const std::string& dir = dir_tmp_5.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "VolumeTextures", error));
    jage::assets::Image wide;
    wide.width = wide.height = 4;
    wide.format = jage::assets::PixelFormat::RGBA16;
    wide.pixels.resize(4 * 4 * 8);
    for (std::size_t i = 0; i < wide.pixels.size(); i += 2) { wide.pixels[i] = static_cast<std::uint8_t>(2699 & 0xFF); wide.pixels[i + 1] = static_cast<std::uint8_t>(2699 >> 8); }
    jage::assets::Image hdr;
    hdr.width = hdr.height = 4;
    hdr.format = jage::assets::PixelFormat::RGBA32F;
    hdr.srgb = false;
    hdr.pixels.assign(4 * 4 * 16, 0);
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/textures")) && p::create_directories(p::join(dir, "assets/volumes")));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/dirt16.png"), jage::assets::encode_png(wide)) && p::write_file(p::join(dir, "assets/textures/lut16.png"), jage::assets::encode_png(wide)));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/dirt.exr"), jage::assets::encode_exr(hdr)));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/volumes/wide.volume.json"), R"({"format":"jage-volume-profile","name":"wide","effects":{"Bloom":{"dirtTexture":{"value":"textures/dirt16.png","override":true}},"ColorLookup":{"texture":{"value":"textures/lut16.png","override":true}}}})"));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/volumes/float.volume.json"), R"({"format":"jage-volume-profile","name":"float","effects":{"Bloom":{"dirtTexture":{"value":"textures/dirt.exr","override":true}}}})"));
    std::uint64_t profiles[2] = {0, 0};
    {
        jage::assets::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const char* paths[2] = {"volumes/wide.volume.json", "volumes/float.volume.json"};
        for (int i = 0; i < 2; ++i) {
            const auto rec = db.find_path(paths[i]);
            const jage::assets::ManifestEntry* entry = rec == nullptr ? db.manifest().find_path(paths[i]) : nullptr;
            profiles[i] = rec != nullptr ? rec->id.value : entry != nullptr ? entry->id.value : 0;
        }
        JAGE_CHECK(profiles[0] != 0 && profiles[1] != 0 && db.save());
    }
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    const auto volume = [](std::uint64_t profile) {
        jage::scene::Document doc;
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(profile));
        doc.create("Post", {}).components["Volume"] = jage::core::json::Value(jage::core::json::Object{{"profile", jage::core::json::Value(std::string(hex))}});
        return doc;
    };
    {
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        const jage::scene::Document doc = volume(profiles[0]);
        std::string bind_error;
        JAGE_CHECK(rn::bind_project_assets(renderer, project, doc, bind_error));
        const jage::rhi::TextureHandle dirt = renderer.textures().texture("textures/dirt16.png"), lut = renderer.textures().texture("textures/lut16.png");
        std::printf("    16-bit dirt and LUT: %s; formats %d %d\n", bind_error.empty() ? "bound" : bind_error.c_str(), dirt.valid() ? static_cast<int>(dev->texture_desc(dirt).format) : -1, lut.valid() ? static_cast<int>(dev->texture_desc(lut).format) : -1);
        JAGE_CHECK(renderer.post_texture_binding("textures/dirt16.png") != nullptr && renderer.post_texture_binding("textures/lut16.png") != nullptr);
        JAGE_CHECK(dirt.valid() && dev->texture_desc(dirt).format == jage::rhi::Format::RGBA8Srgb);
        JAGE_CHECK(lut.valid() && dev->texture_desc(lut).format == jage::rhi::Format::RGBA16Float);
    }
    {
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        const jage::scene::Document doc = volume(profiles[1]);
        std::string bind_error;
        const bool bound = rn::bind_project_assets(renderer, project, doc, bind_error);
        std::printf("    float dirt: %s\n", bind_error.c_str());
        JAGE_CHECK(!bound && bind_error.find("textures/dirt.exr") != std::string::npos && bind_error.find("32-bit float") != std::string::npos);
        JAGE_CHECK(renderer.post_texture_binding("textures/dirt.exr") == nullptr);
    }
    dev->wait_idle();
}

// A render texture holds premultiplied alpha: a blit from a straight-alpha texture multiplies its colour by its alpha, one from a render texture copies
JAGE_TEST(runtime, a_blit_into_a_render_texture_stores_premultiplied_colour) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t straight = renderer.create_texture("blit-straight", 4, 4, rn::TextureFormat::RGBAFloat, true, false);
    const std::uint64_t rt = renderer.create_render_texture("blit-premultiplied", 4, 4);
    const std::uint64_t copy = renderer.create_render_texture("blit-copy", 4, 4);
    JAGE_CHECK(straight != 0 && rt != 0 && copy != 0);
    for (std::uint32_t y = 0; y < 4; ++y)
        for (std::uint32_t x = 0; x < 4; ++x) renderer.runtime_texture(straight)->set_pixel(x, y, {0.8f, 0.4f, 0.2f, 0.5f});
    JAGE_CHECK(renderer.apply_texture(straight));
    dev->begin_frame();
    JAGE_CHECK(renderer.blit(straight, rt));
    JAGE_CHECK(renderer.blit(rt, copy));
    dev->end_frame();
    for (const std::uint64_t id : {rt, copy}) {
        jage::assets::Image out;
        JAGE_CHECK(renderer.read_render_texture(id, out) && out.pixels.size() >= 16);
        if (out.pixels.size() < 16) continue;
        const auto* f = reinterpret_cast<const float*>(out.pixels.data());
        std::printf("    %s: %.3f %.3f %.3f %.3f\n", id == rt ? "from the straight texture" : "from the render texture", static_cast<double>(f[0]), static_cast<double>(f[1]), static_cast<double>(f[2]), static_cast<double>(f[3]));
        JAGE_CHECK(near(f[0], 0.4f, 0.01f) && near(f[1], 0.2f, 0.01f) && near(f[2], 0.1f, 0.01f) && near(f[3], 0.5f, 0.01f));
    }
}

namespace {
// The largest channel magnitude of a render texture read back; -1 when the read fails.
float largest_channel(rn::Renderer& renderer, std::uint64_t rt, std::uint32_t x0 = 0, std::uint32_t x1 = 0xFFFFFFFFu) {
    jage::assets::Image out;
    if (!renderer.read_render_texture(rt, out) || out.pixels.empty()) return -1.0f;
    const auto* f = reinterpret_cast<const float*>(out.pixels.data());
    float largest = 0;
    for (std::uint32_t y = 0; y < out.height; ++y)
        for (std::uint32_t x = x0; x < std::min(x1, out.width); ++x)
            for (std::uint32_t c = 0; c < 4; ++c) largest = std::max(largest, std::fabs(f[(static_cast<std::size_t>(y) * out.width + x) * 4 + c]));
    return largest;
}
}  // namespace

// A new render texture reads back transparent black through read_render_texture and read_pixels, never the memory the device handed out.
JAGE_TEST(runtime, a_new_render_texture_reads_back_transparent) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::render_texture_faults::fill_new_render_textures(true, 0.5f);
        const std::uint64_t rt = renderer.create_render_texture("new-read", 8, 8);
        rn::render_texture_faults::fill_new_render_textures(false);
        const std::uint64_t dst = renderer.create_texture("new-read-into", 8, 8, rn::TextureFormat::RGBA8, true, false);
        for (std::uint32_t y = 0; y < 8; ++y)
            for (std::uint32_t x = 0; x < 8; ++x) renderer.runtime_texture(dst)->set_pixel(x, y, {1, 1, 1, 1});
        const float largest = largest_channel(renderer, rt);
        JAGE_CHECK(renderer.read_pixels(rt, 0, 0, 8, 8, dst, 0, 0));
        const sc::Color read = renderer.runtime_texture(dst)->get_pixel(4, 4);
        std::printf("    a new render texture whose memory held 0.5: read_render_texture largest %.3f, read_pixels %.3f %.3f %.3f %.3f\n", static_cast<double>(largest),
                    static_cast<double>(read.r), static_cast<double>(read.g), static_cast<double>(read.b), static_cast<double>(read.a));
        JAGE_CHECK(largest == 0.0f && read.r == 0.0f && read.g == 0.0f && read.b == 0.0f && read.a == 0.0f);
    }
    jage::jobs::stop();
}

// A blit from a new render texture copies transparent black into its destination, never the source's first memory.
JAGE_TEST(runtime, a_blit_from_a_new_render_texture_copies_transparent) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::render_texture_faults::fill_new_render_textures(true, 0.5f);
        const std::uint64_t src = renderer.create_render_texture("new-blit-src", 8, 8);
        rn::render_texture_faults::fill_new_render_textures(false);
        const std::uint64_t dst = renderer.create_render_texture("new-blit-dst", 8, 8);
        dev->begin_frame();
        JAGE_CHECK(renderer.blit(src, dst));
        dev->end_frame();
        const float largest = largest_channel(renderer, dst);
        std::printf("    a blit from a new render texture whose memory held 0.5: destination largest channel %.3f\n", static_cast<double>(largest));
        JAGE_CHECK(largest == 0.0f);
    }
    jage::jobs::stop();
}

// A camera whose viewport covers half of a texture recreated in the frame leaves the other half transparent, never its first memory.
JAGE_TEST(runtime, a_camera_with_a_partial_viewport_into_a_recreated_texture_leaves_the_rest_transparent) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::CameraTargetScene cs;
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
        world.get<rn::Camera>(cs.target_camera)->viewport = {0, 0, 0.5f, 1};
        JAGE_CHECK(renderer.release_render_texture(cs.render_texture));
        world.advance_tick();
        rn::render_texture_faults::fill_new_render_textures(true, 0.5f);  // the camera's render binds the texture again
        std::vector<std::uint8_t> frame;
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), frame, error));
        rn::render_texture_faults::fill_new_render_textures(false);
        const float right = largest_channel(renderer, cs.render_texture, 33);
        jage::assets::Image out;
        JAGE_CHECK(renderer.read_render_texture(cs.render_texture, out) && out.width == 64);
        const float* corner = reinterpret_cast<const float*>(out.pixels.data());
        std::printf("    a half viewport into a recreated texture whose memory held 0.5: left corner %.3f %.3f %.3f, right half largest channel %.3f\n",
                    static_cast<double>(corner[0]), static_cast<double>(corner[1]), static_cast<double>(corner[2]), static_cast<double>(right));
        JAGE_CHECK(near(corner[0], 0.05f, 0.01f) && near(corner[2], 0.4f, 0.01f) && right == 0.0f);
    }
    jage::jobs::stop();
}

// Sixteen render textures made in one frame clear in one submit: no command list of their own, one upload batch of sixteen clears.
JAGE_TEST(runtime, the_clears_of_render_textures_made_in_one_frame_take_one_submit) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        dev->wait_idle();
        dev->begin_frame();
        const jage::rhi::FrameStats f0 = dev->frame_stats();
        const jage::rhi::UploadStats u0 = dev->upload_stats();
        for (int i = 0; i < 16; ++i) JAGE_CHECK(renderer.create_render_texture("one-submit-" + std::to_string(i), 64, 64) != 0);
        dev->wait_idle();
        const jage::rhi::FrameStats f1 = dev->frame_stats();
        const jage::rhi::UploadStats u1 = dev->upload_stats();
        dev->end_frame();
        const std::uint64_t lists = f1.command_lists - f0.command_lists, batches = u1.batches - u0.batches;
        std::printf("    16 render textures made in one frame: %llu command lists and %llu upload batches for their clears, %llu clears at creation\n", static_cast<unsigned long long>(lists),
                    static_cast<unsigned long long>(batches), static_cast<unsigned long long>(u1.clears_at_creation - u0.clears_at_creation));
        JAGE_CHECK(lists + batches == 1 && u1.clears_at_creation - u0.clears_at_creation == 16);
    }
    jage::jobs::stop();
}

// The bench of 100 render textures of 256 x 256 made in one frame: the creates and the frame after them, through the GPU (manual 15).
JAGE_TEST(runtime, a_hundred_new_render_textures_in_one_frame_cost) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        std::vector<std::uint8_t> frame;
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), frame, error));  // the pipelines are built before the timed part
        dev->wait_idle();
        std::vector<std::uint64_t> made;
        const std::int64_t t0 = p::monotonic_ns();
        for (int i = 0; i < 100; ++i) made.push_back(renderer.create_render_texture("bench-" + std::to_string(i), 256, 256));
        const std::int64_t t1 = p::monotonic_ns();
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), frame, error));
        dev->wait_idle();
        const std::int64_t t2 = p::monotonic_ns();
        std::size_t resident = 0;
        for (const std::uint64_t id : made) resident += renderer.render_texture_resident(id) ? 1 : 0;
        std::printf("    100 render textures of 256 x 256 in one frame: creates %.3f ms, creates and the frame through the GPU %.3f ms\n",
                    static_cast<double>(t1 - t0) / 1e6, static_cast<double>(t2 - t0) / 1e6);
        JAGE_CHECK(resident == 100);
    }
    jage::jobs::stop();
}

JAGE_TEST(runtime, blit_bilinearly_scales_and_render_texture_release_frees_and_recreates) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    // 2x2 checkerboard scaled up to 8x8 distinguishes bilinear filtering (mid-grey centre) from point sampling (0 or 255)
    const std::uint64_t checker = renderer.create_texture("blit-checker", 2, 2, rn::TextureFormat::RGBA8, true, false);
    const std::uint64_t rt = renderer.create_render_texture("blit-dst", 8, 8);
    const std::uint64_t dst = renderer.create_texture("blit-read", 8, 8, rn::TextureFormat::RGBA8, true, false);
    JAGE_CHECK(checker != 0 && rt != 0 && dst != 0 && renderer.render_texture_resident(rt));
    renderer.runtime_texture(checker)->set_pixel(0, 0, {0, 0, 0, 1});
    renderer.runtime_texture(checker)->set_pixel(1, 0, {1, 1, 1, 1});
    renderer.runtime_texture(checker)->set_pixel(0, 1, {1, 1, 1, 1});
    renderer.runtime_texture(checker)->set_pixel(1, 1, {0, 0, 0, 1});
    JAGE_CHECK(renderer.apply_texture(checker));
    dev->begin_frame();
    JAGE_CHECK(renderer.blit(checker, rt));
    JAGE_CHECK(renderer.read_pixels(rt, 0, 0, 8, 8, dst, 0, 0));
    dev->end_frame();
    const sc::Color mid = renderer.runtime_texture(dst)->get_pixel(3, 3);
    JAGE_CHECK(mid.r > 0.35f && mid.r < 0.65f && mid.g > 0.35f && mid.g < 0.65f && mid.b > 0.35f && mid.b < 0.65f);
    // release frees the GPU texture while keeping the id; the next blit recreates it cleanly
    JAGE_CHECK(renderer.release_render_texture(rt));
    JAGE_CHECK(!renderer.render_texture_resident(rt) && renderer.textures().find(rn::Renderer::texture_reference(rt)) == 0);
    const std::uint64_t solid = renderer.create_texture("blit-solid", 2, 2, rn::TextureFormat::RGBA8, false, false);
    for (std::uint32_t y = 0; y < 2; ++y)
        for (std::uint32_t x = 0; x < 2; ++x)
            renderer.runtime_texture(solid)->set_pixel(x, y, {0.9f, 0.2f, 0.1f, 1.0f});
    JAGE_CHECK(renderer.apply_texture(solid));
    dev->begin_frame();
    JAGE_CHECK(renderer.blit(solid, rt));
    JAGE_CHECK(renderer.read_pixels(rt, 0, 0, 8, 8, dst, 0, 0));
    dev->end_frame();
    JAGE_CHECK(renderer.render_texture_resident(rt) && renderer.textures().find(rn::Renderer::texture_reference(rt)) != 0);
    const sc::Color recreated = renderer.runtime_texture(dst)->get_pixel(4, 4);
    JAGE_CHECK(recreated.r > 0.7f && recreated.b < 0.2f);
    // PropertyBlock adopts pre-bound blocks and maps _Color as _BaseColor
    rn::PropertyBlock pre;
    pre.set_color("_Color", {0.2f, 0.9f, 0.3f, 0.5f});
    JAGE_CHECK(renderer.adopt_property_block(9001, std::move(pre)));
    rn::GpuMaterial rec{};
    std::vector<std::string> unknown;
    renderer.property_block(9001)->apply(rec, renderer.textures(), unknown);
    JAGE_CHECK(unknown.empty() && near(rec.base_color[1], 0.9f, 1e-6f) && near(rec.base_color[3], 0.5f, 1e-6f));
    JAGE_CHECK(renderer.destroy_property_block(9001) && renderer.property_block_count() == 0);
    // wrap-guarded read_pixels rejects UINT32_MAX + 2, and nonfinite pixels map NaN/-Inf -> 0 and +Inf -> 255
    JAGE_CHECK(!renderer.read_pixels(rt, UINT32_MAX, 0, 2, 1, dst, 0, 0));
    JAGE_CHECK(!renderer.read_pixels(rt, 0, UINT32_MAX, 1, 2, dst, 0, 0));
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    JAGE_CHECK(rn::linear_to_srgb(qnan) == 0.0f && rn::linear_to_srgb(-inf) == 0.0f && near(rn::linear_to_srgb(inf), 1.0f, 1e-6f));
    rn::RuntimeTexture nonfinite(2, 1, rn::TextureFormat::RGBA8, false);
    nonfinite.set_pixel(0, 0, {qnan, -inf, inf, 1.0f});
    const auto nf_px = nonfinite.get_pixels32();
    JAGE_CHECK(nf_px.size() == 2 && nf_px[0].r == 0 && nf_px[0].g == 0 && nf_px[0].b == 255 && nf_px[0].a == 255);
    jage::jobs::stop();
}

// A skybox material asset loads into MaterialAsset, copies into a RuntimeMaterial, edits sky properties, draws and feeds ambient light.
JAGE_TEST(runtime, a_runtime_skybox_material_edits_and_rebakes_the_sky_and_ambient) {
    jage::rhi::DeviceDesc dd;
    dd.name = "runtime-skybox";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::MaterialAsset asset;
    JAGE_CHECK(asset.from_json(rn::default_sky().to_json(), error) && asset.family() == rn::MaterialFamily::Skybox);
    rn::RuntimeMaterial copy(asset);
    JAGE_CHECK(copy.is_skybox() && copy.shader() == rn::kPhysicalSky);
    const std::uint64_t id = renderer.create_material("runtime-sky", copy);
    JAGE_CHECK(id != 0 && renderer.skybox_bound(id));
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(30, 0, 0);
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::Skybox;
    const jage::ecs::Entity sun = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Light>();
    w.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40, 0, 0);
    w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    w.get<rn::Light>(sun)->intensity = 2.0f;
    const jage::ecs::Entity env = w.create<rn::Environment>();
    w.get<rn::Environment>(env)->skybox.id = id;
    w.get<rn::Environment>(env)->ambient_mode = rn::AmbientMode::Skybox;
    jage::scene::TransformSystem{}.update(w);
    rn::RenderSettings rs;
    rs.width = 64;
    rs.height = 64;
    std::vector<float> first, second;
    JAGE_CHECK(renderer.render_to_float(w, rs, first, error) && renderer.stats().skybox);
    std::array<float, 28> sh0{};
    std::copy(renderer.ambient_probe().begin(), renderer.ambient_probe().end(), sh0.begin());
    rn::RuntimeMaterial* live = renderer.runtime_material(id);
    JAGE_CHECK(live != nullptr && live->set_color("tint", {2.5f, 0.15f, 0.08f, 1.0f}) && live->set_float("exposure", 1.5f));
    JAGE_CHECK(renderer.render_to_float(w, rs, second, error) && renderer.stats().skybox);
    const std::size_t mid = (32u * 64u + 32u) * 4u;
    const std::span<const float, 28> sh1 = renderer.ambient_probe();
    JAGE_CHECK(first[mid + 2] > first[mid] && second[mid] > second[mid + 2]);
    JAGE_CHECK(sh0[11] > sh0[3] && sh1[3] > sh1[11]);
    // sky material on a MeshRenderer and non-sky material on Environment.skybox are both refused with diagnostics
    const std::uint64_t lit_id = renderer.create_material("plain-lit", rn::RuntimeMaterial("Lit"));
    const std::uint64_t quad = renderer.create_mesh("sky-refuse-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    const sc::Vec3 pos[4] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_indices(idx));
    dm->recalculate_bounds();
    const jage::ecs::Entity mr_e = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(mr_e)->mesh.id = rn::Renderer::submesh_id(quad, 0);
    w.get<rn::MeshRenderer>(mr_e)->material.id = id;
    w.get<rn::Environment>(env)->skybox.id = lit_id;
    jage::scene::TransformSystem{}.update(w);
    w.advance_tick();
    struct WarnCap {
        std::size_t sky_on_mesh = 0, nonsky_on_env = 0;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* s = static_cast<WarnCap*>(u);
            if (d.message.find("not on a MeshRenderer") != std::string_view::npos) ++s->sky_on_mesh;
            if (d.message.find("only a sky material can be assigned as Environment.skybox") != std::string_view::npos) ++s->nonsky_on_env;
        }
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&WarnCap::sink, &cap);
    std::vector<float> third;
    JAGE_CHECK(renderer.render_to_float(w, rs, third, error));
    jage::core::set_diagnostic_sink(prev, prev_user);
    JAGE_CHECK(cap.sky_on_mesh == 1 && cap.nonsky_on_env == 1);
    JAGE_CHECK(renderer.destroy_material(lit_id));
    JAGE_CHECK(renderer.destroy_material(id) && !renderer.skybox_bound(id));
}

// Environment.skybox names an id that is no bound sky in hex, as the asset files write it: unbound, and a Lit material.
JAGE_TEST(runtime, a_skybox_that_is_no_bound_sky_is_named_in_hex) {
    jage::rhi::DeviceDesc dd;
    dd.name = "runtime-skybox-hex";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t lit_id = renderer.create_material("plain-lit", rn::RuntimeMaterial("Lit"));
    JAGE_CHECK(lit_id != 0);
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::Skybox;
    const jage::ecs::Entity env = w.create<rn::Environment>();
    w.get<rn::Environment>(env)->skybox.id = 0x00c0ffee12345678ull;
    jage::scene::TransformSystem{}.update(w);
    struct Warnings {
        std::vector<std::string> lines;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("Environment.skybox") != std::string_view::npos) static_cast<Warnings*>(u)->lines.emplace_back(d.message);
        }
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&Warnings::sink, &cap);
    rn::RenderSettings rs;
    rs.width = 32;
    rs.height = 32;
    std::vector<float> img;
    JAGE_CHECK(renderer.render_to_float(w, rs, img, error));
    w.get<rn::Environment>(env)->skybox.id = lit_id;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_float(w, rs, img, error));
    jage::core::set_diagnostic_sink(prev, prev_user);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(lit_id));
    for (const std::string& l : cap.lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(cap.lines.size() == 2);
    JAGE_CHECK(cap.lines.size() == 2 && cap.lines[0] == "Environment.skybox material 00c0ffee12345678 is not bound");
    JAGE_CHECK(cap.lines.size() == 2 && cap.lines[1] == std::string("Environment.skybox material ") + hex + " (Lit): only a sky material can be assigned as Environment.skybox");
}

// A 2x1 runtime texture's wrap mode (clamp vs repeat outside 0..1) and filter mode (point vs bilinear near a texel border) apply
// through shader globals, material textures and property blocks.
JAGE_TEST(runtime, a_runtime_textures_wrap_and_filter_apply_through_globals_materials_and_property_blocks) {
    jage::rhi::DeviceDesc dd;
    dd.name = "runtime-texture-samplers";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    // 2x1 linear texture: texel 0 red, texel 1 blue
    const std::uint64_t tex = renderer.create_texture("sampler-2x1", 2, 1, rn::TextureFormat::RGBA8, true, false);
    JAGE_CHECK(tex != 0);
    rn::RuntimeTexture* rt = renderer.runtime_texture(tex);
    rt->set_pixel(0, 0, {1, 0, 0, 1});
    rt->set_pixel(1, 0, {0, 0, 1, 1});
    rt->sampler.wrap_u = rt->sampler.wrap_v = jage::assets::TextureWrap::Clamp;
    rt->sampler.filter = jage::assets::TextureFilter::Point;
    JAGE_CHECK(renderer.apply_texture(tex));
    const std::string tex_ref = rn::Renderer::texture_reference(tex);
    // full-view quad in front of an orthographic-like camera with flat UV (0, 0) -> _BaseMap_ST sets exact sample UV
    const std::uint64_t quad = renderer.create_mesh("sampler-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    const sc::Vec3 pos[4] = {{-2, -2, 0}, {2, -2, 0}, {2, 2, 0}, {-2, 2, 0}};
    const sc::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const sc::Vec2 uvs[4] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_uvs(0, uvs) && dm->set_indices(idx));
    dm->recalculate_bounds();
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 0, 3};
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
    const jage::ecs::Entity env = w.create<rn::Environment>();
    w.get<rn::Environment>(env)->ambient_mode = rn::AmbientMode::Flat;
    const jage::ecs::Entity quad_e = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(quad_e)->mesh.id = rn::Renderer::submesh_id(quad, 0);
    jage::scene::TransformSystem{}.update(w);
    rn::RenderSettings rs;
    rs.width = 16; rs.height = 16;
    auto center = [&]() -> std::array<float, 3> {
        w.advance_tick();
        std::vector<float> px;
        JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
        const std::size_t off = (8u * 16u + 8u) * 4u;
        return {px[off], px[off + 1], px[off + 2]};
    };
    auto set_tex_sampler = [&](jage::assets::TextureWrap wu, jage::assets::TextureFilter f) {
        jage::assets::SamplerSettings ss = rt->sampler;
        ss.wrap_u = ss.wrap_v = wu;
        ss.filter = f;
        JAGE_CHECK(renderer.set_texture_sampler(tex, ss));
    };
    // (a) shader global texture sampled in an Unlit ShaderGraph at UV _TestUv
    {
        jage::shadergraph::Graph g = jage::shadergraph::new_graph("global-sampler", jage::shadergraph::TargetMaterial::Unlit);
        std::string pt, pu, gerr;
        JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
        JAGE_CHECK(jage::shadergraph::add_property(g, "texture2d", "Tex", "_TestGlobalTex", pt, gerr));
        JAGE_CHECK(jage::shadergraph::add_property(g, "vector2", "Uv", "_TestGlobalUv", pu, gerr));
        JAGE_CHECK(jage::shadergraph::set_property(g, pt, "declaration", jage::core::json::Value("global"), gerr));
        JAGE_CHECK(jage::shadergraph::set_property(g, pu, "declaration", jage::core::json::Value("global"), gerr));
        auto opt = [](std::string_view k, std::string_view val) { jage::core::json::Object o; o.emplace_back(std::string(k), jage::core::json::Value(std::string(val))); return jage::core::json::Value(std::move(o)); };
        std::string nt, nu, ns;
        JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, opt("property", pt), nt, gerr));
        JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, opt("property", pu), nu, gerr));
        JAGE_CHECK(jage::shadergraph::add_node(g, "SampleTexture2D", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ns, gerr));
        JAGE_CHECK(jage::shadergraph::connect(g, nt, 0, ns, 1, gerr));
        JAGE_CHECK(jage::shadergraph::connect(g, nu, 0, ns, 2, gerr));
        std::string base_block;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
        JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, ns, 0, base_block, 0, gerr));
        std::vector<std::string> issues;
        const std::uint32_t gm = rn::add_graph_material(renderer.materials(), renderer.textures(), "test/global-sampler", g, "global-sampler", jage::core::json::Value(jage::core::json::Object{}), {}, {}, issues);
        JAGE_CHECK(issues.empty());
        renderer.bind_material(7001, gm);
        w.get<rn::MeshRenderer>(quad_e)->material.id = 7001;
        renderer.set_global_texture("_TestGlobalTex", renderer.texture_index(tex), 2, 1);
        const float uv_out[4] = {1.25f, 0.5f, 0, 0};
        const float uv_mid[4] = {0.45f, 0.5f, 0, 0};
        renderer.set_global_vector("_TestGlobalUv", uv_out);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto g_clamp = center();
        JAGE_CHECK(g_clamp[2] > 0.8f && g_clamp[0] < 0.2f);
        set_tex_sampler(jage::assets::TextureWrap::Repeat, jage::assets::TextureFilter::Point);
        const auto g_repeat = center();
        JAGE_CHECK(g_repeat[0] > 0.8f && g_repeat[2] < 0.2f);
        renderer.set_global_vector("_TestGlobalUv", uv_mid);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto g_point = center();
        JAGE_CHECK(g_point[0] > 0.9f && g_point[2] < 0.05f);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Bilinear);
        const auto g_bilinear = center();
        JAGE_CHECK(g_bilinear[0] > 0.45f && g_bilinear[0] < 0.75f && g_bilinear[2] > 0.25f && g_bilinear[2] < 0.55f);
        // a sampler quality rule change remaps global texture samplers too
        renderer.set_global_vector("_TestGlobalUv", uv_out);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        rs.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
        const auto g_after_rule = center();
        JAGE_CHECK(g_after_rule[2] > 0.8f && g_after_rule[0] < 0.2f);
        rs.anisotropic_filtering = jage::assets::AnisotropicFiltering::Enable;
    }
    // (b) material texture on an Unlit RuntimeMaterial (_BaseMap_ST = (0, 0, u, 0.5))
    {
        rn::RuntimeMaterial mat("Unlit");
        JAGE_CHECK(mat.set_texture("_BaseMap", tex_ref));
        JAGE_CHECK(mat.set_vector("_BaseMap_ST", {0, 0, 1.25f, 0.5f}));
        const std::uint64_t mid = renderer.create_material("sampler-unlit", mat);
        w.get<rn::MeshRenderer>(quad_e)->material.id = mid;
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto m_clamp = center();
        JAGE_CHECK(m_clamp[2] > 0.8f && m_clamp[0] < 0.2f);
        set_tex_sampler(jage::assets::TextureWrap::Repeat, jage::assets::TextureFilter::Point);
        const auto m_repeat = center();
        JAGE_CHECK(m_repeat[0] > 0.8f && m_repeat[2] < 0.2f);
        JAGE_CHECK(renderer.runtime_material(mid)->set_vector("_BaseMap_ST", {0, 0, 0.45f, 0.5f}));
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto m_point = center();
        JAGE_CHECK(m_point[0] > 0.9f && m_point[2] < 0.05f);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Bilinear);
        const auto m_bilinear = center();
        JAGE_CHECK(m_bilinear[0] > 0.45f && m_bilinear[0] < 0.75f && m_bilinear[2] > 0.25f && m_bilinear[2] < 0.55f);
    }
    // (c) property block overriding _BaseMap with the runtime texture
    {
        rn::RuntimeMaterial base("Unlit");
        JAGE_CHECK(base.set_vector("_BaseMap_ST", {0, 0, 1.25f, 0.5f}));
        const std::uint64_t base_id = renderer.create_material("sampler-pb-base", base);
        w.get<rn::MeshRenderer>(quad_e)->material.id = base_id;
        const std::uint64_t pb = renderer.create_property_block();
        renderer.property_block(pb)->set_texture("_BaseMap", tex_ref);
        JAGE_CHECK(w.add(quad_e, jage::ecs::type_id<rn::MaterialOverride>()));
        w.get<rn::MaterialOverride>(quad_e)->block = pb;
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto p_clamp = center();
        JAGE_CHECK(p_clamp[2] > 0.8f && p_clamp[0] < 0.2f);
        set_tex_sampler(jage::assets::TextureWrap::Repeat, jage::assets::TextureFilter::Point);
        const auto p_repeat = center();
        JAGE_CHECK(p_repeat[0] > 0.8f && p_repeat[2] < 0.2f);
        renderer.property_block(pb)->set_vector("_BaseMap_ST", {0, 0, 0.45f, 0.5f});
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Point);
        const auto p_point = center();
        JAGE_CHECK(p_point[0] > 0.9f && p_point[2] < 0.05f);
        set_tex_sampler(jage::assets::TextureWrap::Clamp, jage::assets::TextureFilter::Bilinear);
        const auto p_bilinear = center();
        JAGE_CHECK(p_bilinear[0] > 0.45f && p_bilinear[0] < 0.75f && p_bilinear[2] > 0.25f && p_bilinear[2] < 0.55f);
        JAGE_CHECK(renderer.destroy_property_block(pb));
    }
    // (d) U and V wrap modes differing on a 2x2 runtime texture: (0,0) red, (1,0) green, (0,1) blue, (1,1) yellow
    {
        const std::uint64_t tex2 = renderer.create_texture("sampler-2x2", 2, 2, rn::TextureFormat::RGBA8, true, false);
        rn::RuntimeTexture* rt2 = renderer.runtime_texture(tex2);
        rt2->set_pixel(0, 0, {1, 0, 0, 1}); rt2->set_pixel(1, 0, {0, 1, 0, 1});
        rt2->set_pixel(0, 1, {0, 0, 1, 1}); rt2->set_pixel(1, 1, {1, 1, 0, 1});
        rt2->sampler.wrap_u = jage::assets::TextureWrap::Clamp;
        rt2->sampler.wrap_v = jage::assets::TextureWrap::Repeat;
        rt2->sampler.filter = jage::assets::TextureFilter::Point;
        JAGE_CHECK(renderer.apply_texture(tex2));
        rn::RuntimeMaterial mat("Unlit");
        JAGE_CHECK(mat.set_texture("_BaseMap", rn::Renderer::texture_reference(tex2)));
        // _BaseMap_ST (0, 0, 1.25, -0.25) -> base_uv for uv=(0,0) gives u=1.25 (clamps to col 1), v=1-(-0.25)=1.25 (wraps to row 0) -> green
        JAGE_CHECK(mat.set_vector("_BaseMap_ST", {0, 0, 1.25f, -0.25f}));
        const std::uint64_t mid = renderer.create_material("sampler-uv-split", mat);
        w.get<rn::MeshRenderer>(quad_e)->material.id = mid;
        w.get<rn::MaterialOverride>(quad_e)->block = 0;
        const auto uv_split = center();
        JAGE_CHECK(uv_split[1] > 0.8f && uv_split[0] < 0.2f && uv_split[2] < 0.2f);
    }
    // (e) imported texture asset with Clamp+Point import settings renders clamped through global, material and property block
    {
        const jage::test::TempDir proj_dir_tmp_6("runtime-imported-sampler", false);
        const std::string& proj_dir = proj_dir_tmp_6.path();
        jage::scene::Project proj;
        JAGE_CHECK(jage::scene::Project::create(proj_dir, "imp", error) && proj.open(proj_dir, error));
        JAGE_CHECK(p::create_directories(p::join(proj_dir, "assets/tex")));
        jage::assets::Image img;
        img.width = 2; img.height = 1;
        img.pixels = {255, 0, 0, 255, 0, 0, 255, 255};
        JAGE_CHECK(p::write_file(p::join(proj_dir, "assets/tex/Imp.png"), jage::assets::encode_png(img)));
        jage::assets::Database db(proj_dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec = db.find_path("tex/Imp.png");
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) {
            if (jage::assets::ManifestEntry* me = db.manifest().find(rec->id)) {
                jage::core::json::Object o = me->settings.type() == jage::core::json::Type::Object ? me->settings.as_object() : jage::core::json::Object{};
                jage::assets::SamplerSettings imp_s;
                imp_s.filter = jage::assets::TextureFilter::Point;
                imp_s.wrap_u = imp_s.wrap_v = imp_s.wrap_w = jage::assets::TextureWrap::Clamp;
                jage::assets::write_sampler_settings(imp_s, o);
                me->settings = jage::core::json::Value(std::move(o));
                db.manifest().touch(me->id);
            }
            JAGE_CHECK(db.save());
            const std::string ref = rn::bind_texture_asset(renderer, db, rec->id.value, error);
            JAGE_CHECK(ref == "tex/Imp.png");
            renderer.set_global_texture("_TestGlobalTex", renderer.textures().find(ref), 2, 1);
            const float uv_out[4] = {1.25f, 0.5f, 0, 0};
            renderer.set_global_vector("_TestGlobalUv", uv_out);
            w.get<rn::MeshRenderer>(quad_e)->material.id = 7001;
            const auto imp_g = center();
            JAGE_CHECK(imp_g[2] > 0.8f && imp_g[0] < 0.2f);
            rn::RuntimeMaterial imp_mat("Unlit");
            JAGE_CHECK(imp_mat.set_texture("_BaseMap", ref) && imp_mat.set_vector("_BaseMap_ST", {0, 0, 1.25f, 0.5f}));
            const std::uint64_t imp_mid = renderer.create_material("sampler-imp-mat", imp_mat);
            w.get<rn::MeshRenderer>(quad_e)->material.id = imp_mid;
            const auto imp_m = center();
            JAGE_CHECK(imp_m[2] > 0.8f && imp_m[0] < 0.2f);
            rn::RuntimeMaterial imp_base("Unlit");
            JAGE_CHECK(imp_base.set_vector("_BaseMap_ST", {0, 0, 1.25f, 0.5f}));
            const std::uint64_t imp_base_id = renderer.create_material("sampler-imp-pb", imp_base);
            const std::uint64_t imp_pb = renderer.create_property_block();
            renderer.property_block(imp_pb)->set_texture("_BaseMap", ref);
            w.get<rn::MeshRenderer>(quad_e)->material.id = imp_base_id;
            w.get<rn::MaterialOverride>(quad_e)->block = imp_pb;
            const auto imp_p = center();
            JAGE_CHECK(imp_p[2] > 0.8f && imp_p[0] < 0.2f);
            // runtime sampler override on the imported texture reaches global, material and property block, and resets on reload without touching disk
            jage::assets::SamplerSettings imp_repeat;
            imp_repeat.filter = jage::assets::TextureFilter::Point;
            imp_repeat.wrap_u = imp_repeat.wrap_v = jage::assets::TextureWrap::Repeat;
            JAGE_CHECK(renderer.set_texture_sampler(ref, imp_repeat));
            w.get<rn::MaterialOverride>(quad_e)->block = 0;
            w.get<rn::MeshRenderer>(quad_e)->material.id = 7001;
            const auto imp_g_rep = center();
            JAGE_CHECK(imp_g_rep[0] > 0.8f && imp_g_rep[2] < 0.2f);
            w.get<rn::MeshRenderer>(quad_e)->material.id = imp_mid;
            const auto imp_m_rep = center();
            JAGE_CHECK(imp_m_rep[0] > 0.8f && imp_m_rep[2] < 0.2f);
            w.get<rn::MeshRenderer>(quad_e)->material.id = imp_base_id;
            w.get<rn::MaterialOverride>(quad_e)->block = imp_pb;
            const auto imp_p_rep = center();
            JAGE_CHECK(imp_p_rep[0] > 0.8f && imp_p_rep[2] < 0.2f);
            // filter change to bilinear blends at u=0.45 on the imported texture too
            const float uv_mid[4] = {0.45f, 0.5f, 0, 0};
            renderer.set_global_vector("_TestGlobalUv", uv_mid);
            jage::assets::SamplerSettings imp_bilin = imp_repeat;
            imp_bilin.wrap_u = imp_bilin.wrap_v = jage::assets::TextureWrap::Clamp;
            imp_bilin.filter = jage::assets::TextureFilter::Bilinear;
            JAGE_CHECK(renderer.set_texture_sampler(ref, imp_bilin));
            w.get<rn::MaterialOverride>(quad_e)->block = 0;
            w.get<rn::MeshRenderer>(quad_e)->material.id = 7001;
            const auto imp_g_bil = center();
            JAGE_CHECK(imp_g_bil[0] > 0.45f && imp_g_bil[0] < 0.75f && imp_g_bil[2] > 0.25f && imp_g_bil[2] < 0.55f);
            // reloading the asset restores its imported Clamp+Point settings
            JAGE_CHECK(renderer.textures().remove(ref));
            JAGE_CHECK(rn::bind_texture_asset(renderer, db, rec->id.value, error) == ref);
            JAGE_CHECK(renderer.textures().sampler_settings(ref).filter == jage::assets::TextureFilter::Point && renderer.textures().sampler_settings(ref).wrap_u == jage::assets::TextureWrap::Clamp);
            JAGE_CHECK(renderer.destroy_property_block(imp_pb));
        }
    }
    // (f) texture without registered sampler settings keeps the engine default (trilinear repeat); empty block slot keeps base sampler
    {
        const std::uint8_t px[4] = {255, 255, 255, 255};
        const std::uint32_t raw_idx = renderer.textures().add_rgba8("test/unregistered-raw", 1, 1, px, false);
        JAGE_CHECK(raw_idx != 0 && !renderer.textures().has_sampler_settings("test/unregistered-raw"));
        renderer.set_global_texture("_UnregisteredGlobal", raw_idx, 1, 1);
        const auto gw = renderer.materials().global_words("_UnregisteredGlobal");
        JAGE_CHECK(gw.size() >= 2 && gw[1] == renderer.textures().sampler());
        rn::PropertyBlock pb;
        pb.set_texture("_BaseMap", "test/unregistered-raw");
        rn::GpuMaterial rec{};
        rec.sampler = 999;
        std::vector<std::string> unk;
        pb.apply(rec, renderer.textures(), unk);
        JAGE_CHECK(unk.empty() && rec.sampler == renderer.textures().sampler());
        rn::PropertyBlock clear_pb;
        clear_pb.set_texture("_BaseMap", "");
        rec.sampler = 777;
        clear_pb.apply(rec, renderer.textures(), unk);
        JAGE_CHECK(unk.empty() && rec.base_map == 0 && rec.sampler == 777);
    }
    jage::jobs::stop();
}

// Bug: PropertyBlock::apply knew only fixed Lit GpuMaterial fields, so shader graph parameters were ignored per renderer.
JAGE_TEST(runtime, a_property_block_overrides_shader_graph_properties_per_renderer) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const jage::test::TempDir dir_tmp_7("runtime-graph-property-block", false);
    const std::string& dir = dir_tmp_7.path();
    JAGE_CHECK(p::create_directories(dir));
    // Unlit shader graph: BaseColor = _Color * _Gain + _TintBias
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("pb_graph", jage::shadergraph::TargetMaterial::Unlit);
    std::string p_col, p_gain, p_bias, n_col, n_gain, n_bias, n_mul, n_add, gerr;
    JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "color", "Color", "_Color", p_col, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "float", "Gain", "_Gain", p_gain, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "vector4", "Bias", "_TintBias", p_bias, gerr));
    auto prop_opt = [](const std::string& pid) {
        jage::core::json::Object o;
        o.emplace_back("property", jage::core::json::Value(pid));
        return jage::core::json::Value(std::move(o));
    };
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, prop_opt(p_col), n_col, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 100, prop_opt(p_gain), n_gain, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 200, prop_opt(p_bias), n_bias, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Multiply", 100, 0, {}, n_mul, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Add", 200, 0, {}, n_add, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_col, 0, n_mul, 0, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_gain, 0, n_mul, 1, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_mul, 2, n_add, 0, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_bias, 0, n_add, 1, gerr));
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, n_add, 2, base_block, 0, gerr));
    const std::string graph_path = p::join(dir, "pb.shadergraph.json");
    JAGE_CHECK(jage::shadergraph::save_graph(graph_path, g, gerr));
    jage::core::json::Value mat;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(
        R"({"format":"jage-material","version":2,"name":"PbGraph","shader":"ShaderGraph","graph":"pb.shadergraph.json","properties":{"_Color":[0.2,0.2,0.2,1.0],"_Gain":1.0,"_TintBias":[0.0,0.0,0.0,0.0]}})",
        mat, perr));
    std::vector<std::string> issues;
    const std::uint32_t base_idx = rn::load_graph_material(renderer.materials(), renderer.textures(), "asset/pb-graph", mat, dir, {}, issues);
    JAGE_CHECK(base_idx != 0xFFFFFFFFu && issues.empty());
    constexpr std::uint64_t kMat = 0x1374000000000001ull;
    renderer.bind_material(kMat, base_idx);
    const std::uint64_t quad = renderer.create_mesh("pb-graph-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    const jage::schema::Vec3 pos[4] = {{-0.8f, -0.8f, 0}, {0.8f, -0.8f, 0}, {0.8f, 0.8f, 0}, {-0.8f, 0.8f, 0}};
    const jage::schema::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_indices(idx));
    dm->recalculate_bounds();
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
    const jage::ecs::Entity left = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
    const jage::ecs::Entity right = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
    w.get<jage::scene::Transform>(left)->position = {-1.1f, 0, 0};
    w.get<jage::scene::Transform>(right)->position = {1.1f, 0, 0};
    w.get<rn::MeshRenderer>(left)->mesh.id = rn::Renderer::submesh_id(quad, 0);
    w.get<rn::MeshRenderer>(right)->mesh.id = rn::Renderer::submesh_id(quad, 0);
    w.get<rn::MeshRenderer>(left)->material.id = kMat;
    w.get<rn::MeshRenderer>(right)->material.id = kMat;
    const std::uint64_t pb1 = renderer.create_property_block();
    const std::uint64_t pb2 = renderer.create_property_block();
    renderer.property_block(pb1)->set_color("_Color", {1, 0, 0, 1});
    renderer.property_block(pb1)->set_float("_Gain", 1.0f);
    renderer.property_block(pb1)->set_float("_NoSuchGraphProp", 2.0f);
    renderer.property_block(pb2)->set_color("_Color", {0, 0, 1, 1});
    renderer.property_block(pb2)->set_float("_Gain", 0.5f);
    renderer.property_block(pb2)->set_vector("_TintBias", {0, 0.8f, 0, 0});
    w.get<rn::MaterialOverride>(left)->block = pb1;
    w.get<rn::MaterialOverride>(right)->block = pb2;
    jage::scene::TransformSystem{}.update(w);
    struct DiagCap {
        int unknown = 0;
        int color_unknown = 0;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<DiagCap*>(u);
            if (d.message.find("_NoSuchGraphProp") != std::string_view::npos) ++c->unknown;
            if (d.message.find("_Color") != std::string_view::npos) ++c->color_unknown;
        }
    } cap;
    void* prev_u = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_u);
    jage::core::set_diagnostic_sink(&DiagCap::sink, &cap);
    rn::RenderSettings rs;
    rs.width = 32; rs.height = 16;
    auto sample = [&](std::uint32_t x, std::uint32_t y, const std::vector<float>& px) -> std::array<float, 3> {
        const std::size_t off = (static_cast<std::size_t>(y) * 32u + x) * 4u;
        return {px[off], px[off + 1], px[off + 2]};
    };
    std::vector<float> px;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
    jage::core::set_diagnostic_sink(prev, prev_u);
    const auto pl = sample(12, 8, px), pr = sample(19, 8, px);
    // left is red (1, 0, 0); right is green+blue (0, 0.8, 0.5); _NoSuchGraphProp warned once, _Color never rejected
    JAGE_CHECK(pl[0] > 0.8f && pl[1] < 0.1f && pl[2] < 0.1f);
    JAGE_CHECK(pr[0] < 0.1f && pr[1] > 0.6f && pr[2] > 0.35f && pr[2] < 0.7f);
    JAGE_CHECK(cap.unknown == 1 && cap.color_unknown == 0);
    // updating pb1 updates left only; removing override restores base grey (0.2, 0.2, 0.2)
    renderer.property_block(pb1)->clear();
    renderer.property_block(pb1)->set_color("_Color", {0, 1, 0, 1});
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
    const auto pl2 = sample(12, 8, px), pr2 = sample(19, 8, px);
    JAGE_CHECK(pl2[1] > 0.8f && pl2[0] < 0.1f && pl2[2] < 0.1f);
    JAGE_CHECK(pr2[0] < 0.1f && pr2[1] > 0.6f && pr2[2] > 0.35f);
    w.get<rn::MaterialOverride>(left)->block = 0;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
    const auto base_px = sample(12, 8, px);
    JAGE_CHECK(base_px[0] > 0.1f && base_px[0] < 0.35f && std::fabs(base_px[0] - base_px[1]) < 0.05f && std::fabs(base_px[0] - base_px[2]) < 0.05f);
    (void)p::remove_directory(dir);
}

// Scene texture loader (bind_texture_asset): 16-bit colour as 8-bit twin, 16-bit data keeps precision, float colour refused by name
JAGE_TEST(runtime, bind_texture_asset_loads_16bit_colour_as_8bit_keeps_data_precision_and_refuses_float) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir_tmp_8("runtime-bind-texture-16bit", false);
    const std::string& dir = dir_tmp_8.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "BindTexture16", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/textures")));
    jage::assets::Image wide;
    wide.width = wide.height = 4;
    wide.format = jage::assets::PixelFormat::RGBA16;
    wide.pixels.resize(4 * 4 * 8);
    const std::uint16_t px[4] = {40000, 2699, 10000, 65535};
    for (std::size_t i = 0; i < 16; ++i) std::memcpy(wide.pixels.data() + i * 8, px, 8);
    const std::vector<std::uint8_t> png16 = jage::assets::encode_png(wide);
    jage::assets::Image gray16 = wide;
    gray16.channels = 1;
    const std::vector<std::uint8_t> png16_gray = jage::assets::encode_png(gray16);
    jage::assets::Image twin;
    JAGE_CHECK(jage::assets::decode_image_rgba8(png16, twin, error));
    jage::assets::Image hdr;
    hdr.width = hdr.height = 4; hdr.format = jage::assets::PixelFormat::RGBA32F; hdr.srgb = false;
    hdr.pixels.assign(4 * 4 * 16, 0);
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/albedo16.png"), png16));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/albedo8.png"), jage::assets::encode_png(twin)));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/height16.png"), png16_gray));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/normal16_bc.png"), png16));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/normal16_none.png"), png16));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/albedo_hdr.exr"), jage::assets::encode_exr(hdr)));
    jage::assets::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const auto id_of = [&](const char* path) -> std::uint64_t {
        const auto rec = db.find_path(path);
        const jage::assets::ManifestEntry* me = rec == nullptr ? db.manifest().find_path(path) : nullptr;
        return rec != nullptr ? rec->id.value : me != nullptr ? me->id.value : 0;
    };
    const std::uint64_t id_c16 = id_of("textures/albedo16.png"), id_c8 = id_of("textures/albedo8.png");
    const std::uint64_t id_h16 = id_of("textures/height16.png"), id_nbc = id_of("textures/normal16_bc.png"), id_nnone = id_of("textures/normal16_none.png"), id_hdr = id_of("textures/albedo_hdr.exr");
    JAGE_CHECK(id_c16 != 0 && id_c8 != 0 && id_h16 != 0 && id_nbc != 0 && id_nnone != 0 && id_hdr != 0);
    if (auto* e = db.manifest().find(jage::assets::AssetId{id_h16})) e->settings = jage::core::json::Value(jage::core::json::Object{{"role", jage::core::json::Value("height")}, {"srgb", jage::core::json::Value(false)}});
    if (auto* e = db.manifest().find(jage::assets::AssetId{id_nbc})) e->settings = jage::core::json::Value(jage::core::json::Object{{"role", jage::core::json::Value("normal")}});
    if (auto* e = db.manifest().find(jage::assets::AssetId{id_nnone})) e->settings = jage::core::json::Value(jage::core::json::Object{{"role", jage::core::json::Value("normal")}, {"compression", jage::core::json::Value("none")}});
    JAGE_CHECK(db.save());
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    std::string err16, err8, errh, errnbc, errnnone, errf;
    const std::string ref16 = rn::bind_texture_asset(renderer, db, id_c16, err16);
    const std::string ref8 = rn::bind_texture_asset(renderer, db, id_c8, err8);
    const std::string refh = rn::bind_texture_asset(renderer, db, id_h16, errh);
    const std::string refnbc = rn::bind_texture_asset(renderer, db, id_nbc, errnbc);
    const std::string refnnone = rn::bind_texture_asset(renderer, db, id_nnone, errnnone);
    const std::string reff = rn::bind_texture_asset(renderer, db, id_hdr, errf);
    const jage::rhi::TextureHandle t16 = renderer.textures().texture(ref16);
    const jage::rhi::TextureHandle t8 = renderer.textures().texture(ref8);
    const jage::rhi::TextureHandle th = renderer.textures().texture(refh);
    const jage::rhi::TextureHandle tnbc = renderer.textures().texture(refnbc);
    const jage::rhi::TextureHandle tnnone = renderer.textures().texture(refnnone);
    std::printf("    scene texture: c16='%s' fmt=%d, c8 fmt=%d, h16='%s' fmt=%d, nbc fmt=%d, nnone fmt=%d, hdr err='%s'\n",
                ref16.c_str(), t16.valid() ? static_cast<int>(dev->texture_desc(t16).format) : -1,
                t8.valid() ? static_cast<int>(dev->texture_desc(t8).format) : -1,
                refh.c_str(), th.valid() ? static_cast<int>(dev->texture_desc(th).format) : -1,
                tnbc.valid() ? static_cast<int>(dev->texture_desc(tnbc).format) : -1,
                tnnone.valid() ? static_cast<int>(dev->texture_desc(tnnone).format) : -1, errf.c_str());
    JAGE_CHECK(ref16 == "textures/albedo16.png" && err16.empty() && t16.valid() && t8.valid() && dev->texture_desc(t16).format == dev->texture_desc(t8).format);
    JAGE_CHECK(refh == "textures/height16.png" && errh.empty() && th.valid() && dev->texture_desc(th).format == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(refnbc == "textures/normal16_bc.png" && errnbc.empty() && tnbc.valid() && dev->texture_desc(tnbc).format != jage::rhi::Format::RG16Unorm && dev->texture_desc(tnbc).format != jage::rhi::Format::RGBA16Float);
    JAGE_CHECK(refnnone == "textures/normal16_none.png" && errnnone.empty() && tnnone.valid() && dev->texture_desc(tnnone).format == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(reff.empty() && errf.find("texture") != std::string::npos && errf.find("textures/albedo_hdr.exr") != std::string::npos && errf.find("32-bit float") != std::string::npos);
    dev->wait_idle();
    (void)p::remove_directory(dir);
}

// A 16-bit gray Height-role texture loaded by script (bind_texture_asset, reader unknown) keeps RGBA16Unorm and matches RGBA16Float on _OcclusionMap and ShaderGraph inputs.
JAGE_TEST(runtime, script_loaded_16bit_gray_texture_keeps_channels_on_occlusion_and_shader_graph) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    const jage::test::TempDir dir_tmp_9("runtime-script-16bit-gray", false);
    const std::string& dir = dir_tmp_9.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ScriptGray16", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/textures")));
    jage::assets::Image gray16;
    gray16.width = gray16.height = 4;
    gray16.format = jage::assets::PixelFormat::RGBA16;
    gray16.srgb = false;
    gray16.channels = 1;
    gray16.pixels.resize(4 * 4 * 8);
    const std::uint16_t px[4] = {52000, 52000, 52000, 65535};
    for (std::size_t i = 0; i < 16; ++i) std::memcpy(gray16.pixels.data() + i * 8, px, 8);
    const std::vector<std::uint8_t> png_gray = jage::assets::encode_png(gray16);
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/height_a.png"), png_gray));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/textures/height_shared.png"), png_gray));
    jage::assets::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const auto id_of = [&](const char* path) -> std::uint64_t {
        const auto rec = db.find_path(path);
        const jage::assets::ManifestEntry* me = rec == nullptr ? db.manifest().find_path(path) : nullptr;
        return rec != nullptr ? rec->id.value : me != nullptr ? me->id.value : 0;
    };
    const std::uint64_t id_a = id_of("textures/height_a.png"), id_shared = id_of("textures/height_shared.png");
    JAGE_CHECK(id_a != 0 && id_shared != 0);
    for (const std::uint64_t id : {id_a, id_shared}) {
        if (auto* e = db.manifest().find(jage::assets::AssetId{id}))
            e->settings = jage::core::json::Value(jage::core::json::Object{{"role", jage::core::json::Value("height")}, {"srgb", jage::core::json::Value(false)}});
    }
    JAGE_CHECK(db.save());

    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    JAGE_CHECK(renderer.textures().add_image("ref/gray16_f16", gray16, true) != 0);

    // Pre-bind height_shared.png through a material's _ParallaxMap (R16Unorm) before script loads it by id
    std::vector<std::string> mat_issues;
    {
        rn::MaterialAsset par;
        par.shader = "Lit";
        par.textures["_ParallaxMap"] = "textures/height_shared.png";
        const rn::MaterialTextureLoader load_shared = [&](const std::string& ref, jage::assets::Image& out) {
            if (ref != "textures/height_shared.png") return false;
            out = gray16;
            return true;
        };
        const rn::MaterialTextureImportLoader imp_shared = [](const std::string&, rn::MaterialTextureImport& out) {
            out.role = jage::assets::TextureRole::Height;
            out.srgb = 0;
            return true;
        };
        (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "rt1423/par-shared", par, load_shared, mat_issues, {}, imp_shared);
        JAGE_CHECK(mat_issues.empty() && renderer.textures().format("textures/height_shared.png") == jage::rhi::Format::R16Unorm);
    }

    std::string err_a, err_s;
    const std::string key_a = rn::bind_texture_asset(renderer, db, id_a, err_a);
    const std::string key_s = rn::bind_texture_asset(renderer, db, id_shared, err_s);
    JAGE_CHECK(!key_a.empty() && err_a.empty() && renderer.textures().format(key_a) == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(!key_s.empty() && err_s.empty() && renderer.textures().format(key_s) == jage::rhi::Format::RGBA16Unorm);

    // Base Lit material (overridden with _OcclusionMap via PropertyBlock)
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {0.8f, 0.8f, 0.8f, 1.0f};
    lit.surface.smoothness = 0.0f;
    lit.surface.occlusion_strength = 1.0f;
    const std::uint32_t lit_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "rt1423/lit", lit, {}, mat_issues);
    JAGE_CHECK(lit_idx != 0xFFFFFFFFu && mat_issues.empty());
    constexpr std::uint64_t kLitMat = 0x1423000000000001ull;
    renderer.bind_material(kLitMat, lit_idx);

    // Unlit ShaderGraph material sampling _DataTex directly into BaseColor (exposes .r, .g, .b)
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("rt1423_graph", jage::shadergraph::TargetMaterial::Unlit);
    std::string p_tex, n_prop, n_samp, gerr;
    JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "texture2d", "DataTex", "_DataTex", p_tex, gerr));
    jage::core::json::Object po;
    po.emplace_back("property", jage::core::json::Value(p_tex));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, jage::core::json::Value(std::move(po)), n_prop, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "SampleTexture2D", 100, 0, {}, n_samp, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_prop, 0, n_samp, 1, gerr));
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, n_samp, 0, base_block, 0, gerr));
    const std::string graph_path = p::join(dir, "rt1423.shadergraph.json");
    JAGE_CHECK(jage::shadergraph::save_graph(graph_path, g, gerr));
    jage::core::json::Value gmat;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(
        R"({"format":"jage-material","version":2,"name":"Rt1423Graph","shader":"ShaderGraph","graph":"rt1423.shadergraph.json"})",
        gmat, perr));
    const std::uint32_t graph_idx = rn::load_graph_material(renderer.materials(), renderer.textures(), "rt1423/graph", gmat, dir, {}, mat_issues);
    JAGE_CHECK(graph_idx != 0xFFFFFFFFu && mat_issues.empty());
    constexpr std::uint64_t kGraphMat = 0x1423000000000002ull;
    renderer.bind_material(kGraphMat, graph_idx);

    const std::uint64_t quad = renderer.create_mesh("rt1423-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    const jage::schema::Vec3 pos[4] = {{-2, -2, 0}, {2, -2, 0}, {2, 2, 0}, {-2, 2, 0}};
    const jage::schema::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const jage::schema::Vec2 uv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_uvs(0, uv) && dm->set_indices(idx));
    dm->recalculate_bounds();

    auto render_with_block = [&](std::uint64_t mat_id, const char* slot, const std::string& tex_key, bool ambient) -> std::array<float, 3> {
        jage::ecs::World w;
        const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
        w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        if (ambient) {
            const jage::ecs::Entity env_e = w.create<jage::scene::Transform, rn::Environment>();
            rn::Environment* env = w.get<rn::Environment>(env_e);
            env->ambient_mode = rn::AmbientMode::Flat;
            env->ambient_sky_color = {0.8f, 0.8f, 0.8f, 1.0f};
            env->reflection_intensity = 0.0f;
        }
        const jage::ecs::Entity ent = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
        w.get<rn::MeshRenderer>(ent)->mesh.id = rn::Renderer::submesh_id(quad, 0);
        w.get<rn::MeshRenderer>(ent)->material.id = mat_id;
        const std::uint64_t pb = renderer.create_property_block();
        renderer.property_block(pb)->set_texture(slot, tex_key);
        w.get<rn::MaterialOverride>(ent)->block = pb;
        jage::scene::TransformSystem{}.update(w);
        rn::RenderSettings rs;
        rs.width = 16; rs.height = 16;
        std::vector<float> out;
        w.advance_tick();
        JAGE_CHECK(renderer.render_to_float(w, rs, out, error));
        (void)renderer.destroy_property_block(pb);
        const std::size_t c = (static_cast<std::size_t>(8) * 16 + 8) * 4;
        return out.size() >= c + 3 ? std::array<float, 3>{out[c], out[c + 1], out[c + 2]} : std::array<float, 3>{0, 0, 0};
    };
    auto max_diff = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return std::max({std::fabs(a[0] - b[0]), std::fabs(a[1] - b[1]), std::fabs(a[2] - b[2])});
    };

    const auto occ_ref = render_with_block(kLitMat, "_OcclusionMap", "ref/gray16_f16", true);
    const auto occ_a = render_with_block(kLitMat, "_OcclusionMap", key_a, true);
    const auto occ_s = render_with_block(kLitMat, "_OcclusionMap", key_s, true);
    const auto sg_ref = render_with_block(kGraphMat, "_DataTex", "ref/gray16_f16", false);
    const auto sg_a = render_with_block(kGraphMat, "_DataTex", key_a, false);
    const auto sg_s = render_with_block(kGraphMat, "_DataTex", key_s, false);
    const float d_occ_a = max_diff(occ_a, occ_ref), d_occ_s = max_diff(occ_s, occ_ref);
    const float d_sg_a = max_diff(sg_a, sg_ref), d_sg_s = max_diff(sg_s, sg_ref);
    std::printf("    script-loaded 16-bit gray: occ ref=%.4f a=%.4f(diff=%.5f) shared=%.4f(diff=%.5f); sg ref=(%.4f,%.4f,%.4f) a=(%.4f,%.4f,%.4f,diff=%.5f) shared=(%.4f,%.4f,%.4f,diff=%.5f)\n",
                static_cast<double>(occ_ref[0]), static_cast<double>(occ_a[0]), static_cast<double>(d_occ_a),
                static_cast<double>(occ_s[0]), static_cast<double>(d_occ_s),
                static_cast<double>(sg_ref[0]), static_cast<double>(sg_ref[1]), static_cast<double>(sg_ref[2]),
                static_cast<double>(sg_a[0]), static_cast<double>(sg_a[1]), static_cast<double>(sg_a[2]), static_cast<double>(d_sg_a),
                static_cast<double>(sg_s[0]), static_cast<double>(sg_s[1]), static_cast<double>(sg_s[2]), static_cast<double>(d_sg_s));
    JAGE_CHECK(d_occ_a < 2e-3f && d_occ_s < 2e-3f && d_sg_a < 2e-3f && d_sg_s < 2e-3f);
    dev->wait_idle();
    (void)p::remove_directory(dir);
}

// A texture the store uploads in its own list behind a busy queue, then sampled through the bindless tables by a draw of the next submit
// (the store's barrier to ShaderRead at the head of that list, as the frame records it): the draw shows the new texels on every repeat.
JAGE_TEST(runtime, a_texture_the_store_uploads_is_drawn_by_the_next_submit_every_time) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    const std::uint32_t kSize = jage::test::sanitized() ? 256u : 2048u;
    constexpr std::uint32_t kOut = 32;
    const std::size_t kRepeats = jage::test::sanitized() ? 12u : 150u;
    constexpr std::uint64_t kKey = 0x5170;
    std::size_t shown = 0, first_wrong = kRepeats;
    LayerMessages layer;
    {
        rn::TextureStore store(*dev);
        jage::ui::CanvasRenderer canvas(*dev);
        r::TextureDesc cd;
        cd.width = cd.height = kOut;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        cd.name = "store-drawn-target";
        const r::TextureHandle color = dev->create_texture(cd);
        const std::uint32_t pitch = r::texture_copy_pitch(kOut * 4);
        r::BufferDesc rb;
        rb.size = std::uint64_t{pitch} * kOut;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "store-drawn-readback";
        const r::BufferHandle readback = dev->create_buffer(rb);
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "store-drawn");
        constexpr std::uint64_t kBusyBytes = 64ull << 20;
        r::BufferDesc bd;
        bd.size = kBusyBytes;
        bd.usage = r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
        bd.name = "store-drawn-busy";
        const r::BufferHandle busy_a = dev->create_buffer(bd), busy_b = dev->create_buffer(bd);
        r::CommandList* busy = dev->create_command_list(r::QueueType::Graphics, "store-drawn-busy");
        jage::ui::DrawList list;
        list.image(jage::ui::Rect{0, 0, static_cast<float>(kOut), static_cast<float>(kOut)}, jage::ui::TextureRef{kKey, kSize, kSize}, jage::ui::Color::rgba(1, 1, 1, 1));
        // red and blue in turn, as floats: the store's own upload path (RGBA16Float)
        jage::assets::Image imgs[2];
        for (int c = 0; c < 2; ++c) {
            imgs[c].width = imgs[c].height = kSize;
            imgs[c].format = jage::assets::PixelFormat::RGBA32F;
            imgs[c].srgb = false;
            imgs[c].pixels.resize(std::size_t{kSize} * kSize * 16);
            const float texel[4] = {c == 0 ? 1.0f : 0.0f, 0.0f, c == 0 ? 0.0f : 1.0f, 1.0f};
            for (std::size_t p = 0; p < imgs[c].pixels.size(); p += 16) std::memcpy(imgs[c].pixels.data() + p, texel, 16);
        }
        r::ResourceState state = r::ResourceState::Common;
        for (std::size_t i = 0; i < kRepeats && canvas.valid(); ++i) {
            const std::string key = "test/store-drawn-" + std::to_string(i);
            // the queue busy with 256 MiB of copies, so the store's copies and the draw queue up behind it together
            busy->begin();
            for (int k = 0; k < 4; ++k) busy->copy_buffer(busy_a, 0, busy_b, 0, kBusyBytes);  // one direction: each buffer in one copy state
            busy->end();
            r::CommandList* busy_lists[] = {busy};
            (void)dev->submit(r::QueueType::Graphics, busy_lists);
            if (store.add_image(key, imgs[i % 2], true) == 0) break;
            dev->begin_frame();
            canvas.begin_frame();
            canvas.set_external_image(kKey, store.texture(key));
            cl->begin();
            const std::vector<r::TextureBarrier> fresh = store.pending_barriers();
            cl->barrier(fresh, {});
            const r::TextureBarrier to_rt[] = {{color, state, r::ResourceState::RenderTarget}};
            cl->barrier(to_rt, {});
            r::RenderPassDesc rp;
            rp.name = "store-drawn";
            rp.color_count = 1;
            rp.colors[0].texture = color;
            cl->begin_render_pass(rp);
            canvas.render(list, *cl, kOut, kOut, kOut, kOut);
            cl->end_render_pass();
            const r::TextureBarrier to_copy[] = {{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
            cl->barrier(to_copy, {});
            cl->copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, pitch);
            cl->end();
            r::CommandList* lists[] = {cl};
            dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
            state = r::ResourceState::CopySource;
            if (const auto* px = static_cast<const std::uint8_t*>(dev->map(readback)); px != nullptr) {
                const std::uint8_t* c = px + std::size_t{kOut / 2} * pitch + std::size_t{kOut / 2} * 4;
                const bool right = i % 2 == 0 ? c[0] > 200 && c[2] < 40 : c[2] > 200 && c[0] < 40;
                if (right) ++shown;
                else if (first_wrong == kRepeats) { first_wrong = i; std::printf("    repeat %zu drew %u,%u,%u\n", i, c[0], c[1], c[2]); }
            }
            dev->unmap(readback);
            dev->end_frame();
            (void)store.remove(key);
        }
        dev->wait_idle();
        dev->destroy_command_list(cl);
        dev->destroy_command_list(busy);
        dev->destroy(busy_a);
        dev->destroy(busy_b);
        dev->destroy(readback);
        dev->destroy(color);
    }
    std::printf("    a %u x %u texture the store uploads, drawn by the next submit: shown %zu of %zu repeats, first wrong %zu; debug and validation layer messages %llu\n", kSize, kSize, shown, kRepeats,
                first_wrong, static_cast<unsigned long long>(layer.count.load()));
    JAGE_CHECK(shown == kRepeats && layer.count.load() == 0);
}

// The backend's fault hook holds the next graphics submit on the GPU until release_held_queue; false: no hook.
bool hold_graphics_queue(const jage::rhi::Device& d) {
    switch (d.capabilities().backend) {
#if defined(__APPLE__)
        case jage::rhi::Backend::Metal: jage::rhi::metal_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(_WIN32)
        case jage::rhi::Backend::D3D12: jage::rhi::d3d12_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(JAGE_RHI_VULKAN)
        case jage::rhi::Backend::Vulkan: jage::rhi::vulkan_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(JAGE_RHI_GLES)
        case jage::rhi::Backend::Gles: jage::rhi::gles_faults::hold_next_graphics_submit(); return true;
#endif
        default: return false;
    }
}
void release_graphics_queue(const jage::rhi::Device& d) {
    switch (d.capabilities().backend) {
#if defined(__APPLE__)
        case jage::rhi::Backend::Metal: jage::rhi::metal_faults::release_held_queue(); break;
#endif
#if defined(_WIN32)
        case jage::rhi::Backend::D3D12: jage::rhi::d3d12_faults::release_held_queue(); break;
#endif
#if defined(JAGE_RHI_VULKAN)
        case jage::rhi::Backend::Vulkan: jage::rhi::vulkan_faults::release_held_queue(); break;
#endif
#if defined(JAGE_RHI_GLES)
        case jage::rhi::Backend::Gles: jage::rhi::gles_faults::release_held_queue(); break;
#endif
        default: break;
    }
}

// A load without frames through the store's staging pool stays within its cap of 64 MiB (manual 15), reached by bytes on every device:
// the queue is held until the store waits, and 72 volumes of 1 MiB fill the 64 MiB cap with 72 MiB of texels.
JAGE_TEST(runtime, a_load_without_frames_keeps_the_stores_staging_under_its_cap) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    constexpr std::uint32_t kSide = 512, kDepth = 1;  // 1 MiB of texels per volume: 72 MiB reaches the 64 MiB cap by bytes
    constexpr std::size_t kVolumes = 72;              // the cap takes 64 MiB
    constexpr std::uint64_t kCap = std::uint64_t{64} << 20;
    const auto held_staging = [&] {
        std::uint64_t bytes = 0;
        for (const r::MemoryUse& m : dev->memory_by_name())
            if (m.name == "texture-staging" || m.name == "texture-staging-reused" || m.name == "volume-staging") bytes += m.bytes;
        return bytes;
    };
    std::uint64_t peak = 0;
    std::size_t added = 0;
    LayerMessages layer;
    {
        rn::TextureStore store(*dev);
        const std::vector<std::uint8_t> texels(std::size_t{kSide} * kSide * kDepth * 4, 0x5a);
        // one frame open over the load, so the device counts the store's wait at the cap; the queue held until it waits
        dev->begin_frame();
        const bool held = hold_graphics_queue(*dev);
        r::CommandList* first = dev->create_command_list(r::QueueType::Graphics, "load-held");
        first->begin();
        first->end();
        r::CommandList* first_lists[] = {first};
        (void)dev->submit(r::QueueType::Graphics, first_lists);
        dev->destroy_command_list(first);
        const std::int64_t held_at = p::monotonic_ns();
        const std::uint64_t errors_before = dev->gpu_errors();
        std::atomic<bool> loaded{false};
        std::int64_t waited_at = 0, ended_at = 0;
        std::thread releaser([&] {
            if (!held) return;
            while (!loaded.load(std::memory_order_acquire)) {
                if (dev->frame_stats().gpu_waits > 0) { waited_at = p::monotonic_ns(); break; }
                if (dev->gpu_errors() != errors_before) { ended_at = p::monotonic_ns(); break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            release_graphics_queue(*dev);
        });
        for (std::size_t i = 0; i < kVolumes; ++i) {
            if (store.add_volume("test/load-" + std::to_string(i), kSide, kSide, kDepth, texels, false) != 0) ++added;
            peak = std::max(peak, held_staging());
        }
        loaded.store(true, std::memory_order_release);
        releaser.join();
        const rn::TextureStore::StagingStats st = store.staging_stats();
        const double to_wait = waited_at != 0 ? static_cast<double>(waited_at - held_at) / 1e9 : -1.0;
        std::printf("    %zu volumes of 1 MiB without a frame, the queue %s: %zu added, staging held at most %.1f MiB (cap 64 MiB); the store: peak %.1f MiB in %llu buffers, %llu cap "
                    "waits; the first wait %.3f s after the hold\n", kVolumes, held ? "held until the store waits" : "not held (no hook)", added, static_cast<double>(peak) / 1048576.0,
                    static_cast<double>(st.peak) / 1048576.0, static_cast<unsigned long long>(st.buffers), static_cast<unsigned long long>(st.waits), to_wait);
        if (ended_at != 0)
            std::printf("    FAIL the hook's hold ended by the GPU's timeout after %.1f s, before the store waited at its cap\n", static_cast<double>(ended_at - held_at) / 1e9);
        JAGE_CHECK(held && ended_at == 0);
        JAGE_CHECK(added == kVolumes && st.peak <= kCap && st.waits > 0 && waited_at != 0);
        dev->end_frame();
        dev->wait_idle();
    }
    std::printf("    debug and validation layer messages %llu\n", static_cast<unsigned long long>(layer.count.load()));
    JAGE_CHECK((dev->memory_by_name().empty() || peak <= kCap) && layer.count.load() == 0);
}

// Acceptance: a material whose texture or graph slot names a missing asset emits one warning per (asset, requester) naming both the material asset and the slot.
JAGE_TEST(runtime, missing_material_slot_warnings_name_material_and_slot) {
    const jage::test::TempDir root_tmp_10("runtime-material-slot-requester", false);
    const std::string& root = root_tmp_10.path();
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "matslot", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/graphs")));
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
    {
        jage::shadergraph::Graph g = jage::shadergraph::new_graph("Flag", jage::shadergraph::TargetMaterial::Lit);
        std::string pid, nprop, nsamp, base_block;
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
        JAGE_CHECK(jage::shadergraph::add_property(g, "texture2d", "MainTex", "_MainTex", pid, error));
        jage::core::json::Object pset;
        pset.emplace_back("property", jage::core::json::Value(pid));
        JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0.0f, 0.0f, jage::core::json::Value(std::move(pset)), nprop, error));
        JAGE_CHECK(jage::shadergraph::add_node(g, "SampleTexture2D", 1.0f, 0.0f, jage::core::json::Value(jage::core::json::Object{}), nsamp, error));
        JAGE_CHECK(jage::shadergraph::connect(g, nprop, 0, nsamp, 1, error));
        JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, nsamp, 0, base_block, 0, error));
        JAGE_CHECK(jage::shadergraph::save_graph(p::join(root, "assets/graphs/flag.shadergraph.json"), g, error));
    }
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/hull.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Hull", "shader": "Lit", "textures": {"_BaseMap": "textures/missing_albedo.png", "_BumpMap": "1445000000000011", "_OcclusionMap": "textures/deleted_ao.png"}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/water.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Water", "shader": "ShaderGraph", "graph": "graphs/missing_water.shadergraph.json", "properties": {}, "textures": {}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/flag.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Flag", "shader": "ShaderGraph", "graph": "graphs/flag.shadergraph.json", "properties": {}, "textures": {"_MainTex": "textures/missing_flag.png"}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/sky.skybox.json"),
        R"({"format": "jage-material", "version": 2, "name": "Sky", "shader": "JAGE/PanoramaSky", "textures": {"panorama": "textures/missing_sky.hdr"}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/scorch.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Scorch", "shader": "Decal", "textures": {"Base_Map": "textures/missing_decal.png"}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"),
        R"({"version": 1, "default_licence": "proprietary", "entries": [
            {"id": "1445000000000010", "path": "materials/hull.material.json", "licence": "proprietary"},
            {"id": "1445000000000012", "path": "textures/deleted_ao.png", "licence": "proprietary", "missing": true},
            {"id": "1445000000000020", "path": "materials/water.material.json", "licence": "proprietary"},
            {"id": "1445000000000030", "path": "materials/sky.skybox.json", "licence": "proprietary"},
            {"id": "1445000000000040", "path": "materials/scorch.material.json", "licence": "proprietary"},
            {"id": "1445000000000050", "path": "materials/flag.material.json", "licence": "proprietary"}
        ]})"));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"),
        R"({"format": "jage-scene", "version": 1, "name": "main", "kind": "scene", "entities": ["aaaaab", "aaaaac"]})"));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/aaaaab.json"),
        R"({"id": "aaaaab", "name": "Ship", "enabled": true, "components": {
            "Transform": {"position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]},
            "MeshRenderer": {"material": "1445000000000010", "materials": ["1445000000000010", "1445000000000020", "1445000000000050"]},
            "Environment": {"skybox": "1445000000000030"}
        }})"));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/aaaaac.json"),
        R"({"id": "aaaaac", "name": "Mark", "enabled": true, "components": {
            "Transform": {"position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]},
            "DecalProjector": {"material": "1445000000000040"}
        }})"));
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    dd.name = "material-slot-requester";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (!dev) { (void)p::remove_directory(root); return; }
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    struct DiagCapture {
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<DiagCapture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    for (int pass = 0; pass < 2; ++pass) {
        rn::Renderer renderer(*dev);
        std::string berr;
        (void)rn::bind_project_assets(renderer, project, db, doc, berr);
    }
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    (void)p::remove_directory(root);
    auto count_matching = [&](std::string_view a, std::string_view b) {
        int n = 0;
        for (const std::string& m : cap.warnings)
            if (m.find(a) != std::string::npos && m.find(b) != std::string::npos) ++n;
        return n;
    };
    const int base_w = count_matching("textures/missing_albedo.png", "requested by material materials/hull.material.json slot _BaseMap");
    const int bump_w = count_matching("1445000000000011", "requested by material materials/hull.material.json slot _BumpMap");
    const int ao_w = count_matching("1445000000000012", "requested by material materials/hull.material.json slot _OcclusionMap");
    const int graph_w = count_matching("graphs/missing_water.shadergraph.json", "requested by material materials/water.material.json slot graph");
    const int sg_tex_w = count_matching("textures/missing_flag.png", "requested by material materials/flag.material.json slot _MainTex");
    const int sky_w = count_matching("textures/missing_sky.hdr", "requested by material materials/sky.skybox.json slot panorama");
    const int decal_w = count_matching("textures/missing_decal.png", "requested by material materials/scorch.material.json slot Base_Map");
    std::printf("    material-slot warnings: total=%zu base=%d bump=%d ao=%d graph=%d sg_tex=%d sky=%d decal=%d\n",
                cap.warnings.size(), base_w, bump_w, ao_w, graph_w, sg_tex_w, sky_w, decal_w);
    JAGE_CHECK(base_w == 1 && bump_w == 1 && ao_w == 1 && graph_w == 1 && sg_tex_w == 1 && sky_w == 1 && decal_w == 1);
}

// Per-instance shader graph property block overrides batch into one draw, split on differing textures, and match per-material pixels.
JAGE_TEST(runtime, shader_graph_property_blocks_batch_per_instance_and_match_per_material_pixels) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const jage::test::TempDir dir_tmp_11("runtime-graph-pb-batch", false);
    const std::string& dir = dir_tmp_11.path();
    JAGE_CHECK(p::create_directories(dir));
    // Unlit shader graph: BaseColor = SampleTexture2D(_BaseMap, uv * _BaseMap_ST.xy + _BaseMap_ST.zw) * _Color * _Gain + _TintBias
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("pb_batch_graph", jage::shadergraph::TargetMaterial::Unlit);
    std::string p_tex, p_col, p_gain, p_bias, n_tex, n_col, n_gain, n_bias, n_samp, n_mul1, n_mul2, n_add, gerr;
    JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "texture2d", "BaseMap", "_BaseMap", p_tex, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "color", "Color", "_Color", p_col, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "float", "Gain", "_Gain", p_gain, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "vector4", "Bias", "_TintBias", p_bias, gerr));
    auto prop_opt = [](const std::string& pid) {
        jage::core::json::Object o;
        o.emplace_back("property", jage::core::json::Value(pid));
        return jage::core::json::Value(std::move(o));
    };
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, prop_opt(p_tex), n_tex, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 100, prop_opt(p_col), n_col, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 200, prop_opt(p_gain), n_gain, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 300, prop_opt(p_bias), n_bias, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "SampleTexture2D", 100, 0, {}, n_samp, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Multiply", 200, 0, {}, n_mul1, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Multiply", 300, 0, {}, n_mul2, gerr));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Add", 400, 0, {}, n_add, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_tex, 0, n_samp, 1, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_samp, 0, n_mul1, 0, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_col, 0, n_mul1, 1, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_mul1, 2, n_mul2, 0, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_gain, 0, n_mul2, 1, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_mul2, 2, n_add, 0, gerr));
    JAGE_CHECK(jage::shadergraph::connect(g, n_bias, 0, n_add, 1, gerr));
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, n_add, 2, base_block, 0, gerr));
    const std::string graph_path = p::join(dir, "pb_batch.shadergraph.json");
    JAGE_CHECK(jage::shadergraph::save_graph(graph_path, g, gerr));

    // Two distinct runtime textures (tex_a: half white / half grey gradient; tex_b: solid blue)
    auto make_tex = [&](const char* name, auto fill) -> std::string {
        const std::uint64_t tid = renderer.create_texture(name, 4, 4, rn::TextureFormat::RGBA8, false, false);
        std::vector<sc::Color> px(16, sc::Color{1, 1, 1, 1});
        for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) fill(x, y, px[y * 4 + x]);
        JAGE_CHECK(renderer.runtime_texture(tid)->set_pixels(px));
        return renderer.texture_reference(tid);
    };
    const std::string tex_a = make_tex("pb-batch-a", [](std::uint32_t x, std::uint32_t y, sc::Color& c) {
        c = {x < 2 ? 1.0f : 0.55f, y < 2 ? 1.0f : 0.7f, 0.86f, 1.0f};
    });
    const std::string tex_b = make_tex("pb-batch-b", [](std::uint32_t, std::uint32_t, sc::Color& c) {
        c = {0.16f, 0.31f, 1.0f, 1.0f};
    });

    auto jv = [](float f) { return jage::core::json::Value(static_cast<double>(f)); };
    auto make_mat_json = [&](const sc::Color& c, float gain, const sc::Vec4& bias, const sc::Vec4& st, const std::string& tex) {
        jage::core::json::Object props;
        props.emplace_back("_Color", jage::core::json::Value(jage::core::json::Array{jv(c.r), jv(c.g), jv(c.b), jv(c.a)}));
        props.emplace_back("_Gain", jv(gain));
        props.emplace_back("_TintBias", jage::core::json::Value(jage::core::json::Array{jv(bias.x), jv(bias.y), jv(bias.z), jv(bias.w)}));
        props.emplace_back("_BaseMap_ST", jage::core::json::Value(jage::core::json::Array{jv(st.x), jv(st.y), jv(st.z), jv(st.w)}));
        if (!tex.empty()) props.emplace_back("_BaseMap", jage::core::json::Value(tex));
        jage::core::json::Object root;
        root.emplace_back("format", jage::core::json::Value("jage-material"));
        root.emplace_back("version", jage::core::json::Value(2));
        root.emplace_back("name", jage::core::json::Value("PbBatch"));
        root.emplace_back("shader", jage::core::json::Value("ShaderGraph"));
        root.emplace_back("graph", jage::core::json::Value("pb_batch.shadergraph.json"));
        root.emplace_back("properties", jage::core::json::Value(std::move(props)));
        return jage::core::json::Value(std::move(root));
    };

    const std::uint64_t quad = renderer.create_mesh("pb-batch-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    const sc::Vec3 pos[4] = {{-0.45f, -0.45f, 0}, {0.45f, -0.45f, 0}, {0.45f, 0.45f, 0}, {-0.45f, 0.45f, 0}};
    const sc::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const sc::Vec2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_uvs(0, uvs) && dm->set_indices(idx));
    dm->recalculate_bounds();

    // Flush runtime textures so TextureStore holds tex_a and tex_b before material load
    {
        jage::ecs::World init_w;
        const jage::ecs::Entity cam = init_w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
        init_w.get<jage::scene::Transform>(cam)->position = {0, 0, 5};
        jage::scene::TransformSystem{}.update(init_w);
        rn::RenderSettings rs; rs.width = 16; rs.height = 16; rs.msaa = 1; rs.post = false;
        std::vector<std::uint8_t> tmp;
        JAGE_CHECK(renderer.render_to_image(init_w, rs, tmp, error));
    }

    // 1. Pixel-identical check: 16 quads with distinct colour, gain, vector bias and _BaseMap_ST
    constexpr std::uint32_t kGrid = 4, kCount = kGrid * kGrid;
    std::vector<sc::Color> colors(kCount);
    std::vector<float> gains(kCount);
    std::vector<sc::Vec4> biases(kCount), sts(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        const float u = static_cast<float>(i % kGrid) / static_cast<float>(kGrid - 1);
        const float v = static_cast<float>(i / kGrid) / static_cast<float>(kGrid - 1);
        colors[i] = {0.15f + 0.8f * u, 0.15f + 0.8f * v, 0.9f - 0.7f * u, 1.0f};
        gains[i] = 0.5f + 0.05f * static_cast<float>(i);
        biases[i] = {0.02f * static_cast<float>(i % 4), 0.03f * static_cast<float>(i / 4), 0.01f * static_cast<float>(i), 0.0f};
        sts[i] = {1.0f + 0.25f * static_cast<float>(i % 3), 1.0f, 0.25f * static_cast<float>(i % 2), 0.25f * static_cast<float>((i / 2) % 2)};
    }
    rn::RenderSettings rs;
    rs.width = 128; rs.height = 128; rs.msaa = 1; rs.post = false; rs.shadows = false;
    auto setup_grid_world = [&](jage::ecs::World& w, std::vector<jage::ecs::Entity>& ents) {
        const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 0, 6};
        w.get<rn::Camera>(cam)->orthographic = true;
        w.get<rn::Camera>(cam)->ortho_size = 2.5f;
        w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        ents.clear();
        for (std::uint32_t i = 0; i < kCount; ++i) {
            const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
            w.get<jage::scene::Transform>(e)->position = {-1.5f + static_cast<float>(i % kGrid), -1.5f + static_cast<float>(i / kGrid), 0};
            w.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(quad, 0);
            ents.push_back(e);
        }
    };
    // Path A: 16 separate materials (reference oracle)
    std::vector<std::uint8_t> per_mat_rgba;
    {
        rn::Renderer ref_r(*dev);
        JAGE_CHECK(ref_r.init(error));
        const std::uint64_t rq = ref_r.create_mesh("ref-quad");
        rn::DynamicMesh* rdm = ref_r.dynamic_mesh(rq);
        JAGE_CHECK(rdm->set_positions(pos) && rdm->set_normals(nrm) && rdm->set_uvs(0, uvs) && rdm->set_indices(idx));
        rdm->recalculate_bounds();
        const std::uint64_t rtid = ref_r.create_texture("pb-batch-a", 4, 4, rn::TextureFormat::RGBA8, false, false);
        std::vector<sc::Color> rpx(16, sc::Color{1, 1, 1, 1});
        for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x)
            rpx[y * 4 + x] = {x < 2 ? 1.0f : 0.55f, y < 2 ? 1.0f : 0.7f, 0.86f, 1.0f};
        JAGE_CHECK(ref_r.runtime_texture(rtid)->set_pixels(rpx));
        const std::string rtex = ref_r.texture_reference(rtid);
        {
            jage::ecs::World iw;
            const jage::ecs::Entity c = iw.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
            iw.get<jage::scene::Transform>(c)->position = {0, 0, 5};
            jage::scene::TransformSystem{}.update(iw);
            std::vector<std::uint8_t> tmp;
            JAGE_CHECK(ref_r.render_to_image(iw, rs, tmp, error));
        }
        jage::ecs::World w;
        std::vector<jage::ecs::Entity> ents;
        setup_grid_world(w, ents);
        for (std::uint32_t i = 0; i < kCount; ++i) {
            std::vector<std::string> issues;
            const std::uint32_t mi = rn::load_graph_material(ref_r.materials(), ref_r.textures(), "ref/m" + std::to_string(i), make_mat_json(colors[i], gains[i], biases[i], sts[i], rtex), dir, {}, issues);
            JAGE_CHECK(mi != 0xFFFFFFFFu && issues.empty());
            const std::uint64_t mk = 0x1385000000001000ull + i;
            ref_r.bind_material(mk, mi);
            w.get<rn::MeshRenderer>(ents[i])->mesh.id = rn::Renderer::submesh_id(rq, 0);
            w.get<rn::MeshRenderer>(ents[i])->material.id = mk;
        }
        jage::scene::TransformSystem{}.update(w);
        JAGE_CHECK(ref_r.render_to_image(w, rs, per_mat_rgba, error));
        dev->wait_idle();
    }
    // Path B: 1 shared base material + 16 property blocks
    std::vector<std::string> base_issues;
    const std::uint32_t base_idx = rn::load_graph_material(renderer.materials(), renderer.textures(), "batch/base", make_mat_json({0.2f, 0.2f, 0.2f, 1.0f}, 1.0f, {0, 0, 0, 0}, {1, 1, 0, 0}, tex_a), dir, {}, base_issues);
    JAGE_CHECK(base_idx != 0xFFFFFFFFu && base_issues.empty());
    constexpr std::uint64_t kBaseMat = 0x1385000000000001ull;
    renderer.bind_material(kBaseMat, base_idx);
    const std::size_t mats_before_pb = renderer.materials().count();
    std::vector<std::uint8_t> batched_rgba;
    std::vector<std::uint64_t> grid_pbs(kCount);
    {
        jage::ecs::World w;
        std::vector<jage::ecs::Entity> ents;
        setup_grid_world(w, ents);
        for (std::uint32_t i = 0; i < kCount; ++i) {
            w.get<rn::MeshRenderer>(ents[i])->material.id = kBaseMat;
            const std::uint64_t pb = renderer.create_property_block();
            grid_pbs[i] = pb;
            renderer.property_block(pb)->set_color("_Color", colors[i]);
            renderer.property_block(pb)->set_float("_Gain", gains[i]);
            renderer.property_block(pb)->set_vector("_TintBias", biases[i]);
            renderer.property_block(pb)->set_texture_scale_offset("_BaseMap", sts[i]);
            w.get<rn::MaterialOverride>(ents[i])->block = pb;
        }
        jage::scene::TransformSystem{}.update(w);
        JAGE_CHECK(renderer.render_to_image(w, rs, batched_rgba, error));
        const rn::RenderStats st16 = renderer.stats();
        std::size_t diff_bytes = 0;
        for (std::size_t k = 0; k < std::min(per_mat_rgba.size(), batched_rgba.size()); ++k) if (per_mat_rgba[k] != batched_rgba[k]) ++diff_bytes;
        std::printf("    16-quad oracle: draws=%u buckets=%u derived=%u mats_added=%zu diff_bytes=%zu\n",
                    st16.draws, st16.buckets, st16.derived_materials, renderer.materials().count() - mats_before_pb, diff_bytes);
        JAGE_CHECK(per_mat_rgba.size() == batched_rgba.size() && diff_bytes == 0);
        JAGE_CHECK(st16.draws == 1 && st16.buckets == 1 && st16.derived_materials == 0 && renderer.materials().count() == mats_before_pb);

        // 2. Texture override splits the batch; clearing texture override merges back
        renderer.property_block(grid_pbs[0])->set_texture("_BaseMap", tex_b);
        w.advance_tick();
        std::vector<std::uint8_t> split_rgba;
        JAGE_CHECK(renderer.render_to_image(w, rs, split_rgba, error));
        const rn::RenderStats st_split = renderer.stats();
        std::printf("    texture split: draws=%u buckets=%u derived=%u\n", st_split.draws, st_split.buckets, st_split.derived_materials);
        JAGE_CHECK(st_split.draws == 2 && st_split.buckets == 2 && st_split.derived_materials == 1);
        JAGE_CHECK(split_rgba != batched_rgba);
        renderer.property_block(grid_pbs[0])->remove("_BaseMap");
        w.advance_tick();
        std::vector<std::uint8_t> merged_rgba;
        JAGE_CHECK(renderer.render_to_image(w, rs, merged_rgba, error));
        const rn::RenderStats st_merged = renderer.stats();
        JAGE_CHECK(st_merged.draws == 1 && st_merged.buckets == 1 && st_merged.derived_materials == 0 && merged_rgba == batched_rgba);
        for (const std::uint64_t pb : grid_pbs) JAGE_CHECK(renderer.destroy_property_block(pb));
    }

    // 3. 1,000 renderers each with their own colour: draws, materials and frame time
    {
        rn::Renderer bench_r(*dev);
        JAGE_CHECK(bench_r.init(error));
        const std::uint64_t bq = bench_r.create_mesh("bench-quad");
        rn::DynamicMesh* bdm = bench_r.dynamic_mesh(bq);
        JAGE_CHECK(bdm->set_positions(pos) && bdm->set_normals(nrm) && bdm->set_uvs(0, uvs) && bdm->set_indices(idx));
        bdm->recalculate_bounds();
        std::vector<std::string> issues;
        const std::uint32_t bmat = rn::load_graph_material(bench_r.materials(), bench_r.textures(), "bench/base", make_mat_json({0.2f, 0.2f, 0.2f, 1.0f}, 1.0f, {0, 0, 0, 0}, {1, 1, 0, 0}, ""), dir, {}, issues);
        JAGE_CHECK(bmat != 0xFFFFFFFFu && issues.empty());
        constexpr std::uint64_t kBenchMat = 0x1385000000002001ull;
        bench_r.bind_material(kBenchMat, bmat);
        const std::size_t mats0 = bench_r.materials().count();
        jage::ecs::World bw;
        const jage::ecs::Entity cam = bw.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
        bw.get<jage::scene::Transform>(cam)->position = {0, 0, 30};
        bw.get<rn::Camera>(cam)->orthographic = true;
        bw.get<rn::Camera>(cam)->ortho_size = 15.0f;
        bw.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        bw.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        constexpr std::uint32_t kCols = 40, kRows = 25, kRenderers = kCols * kRows;
        std::vector<std::uint64_t> pbs(kRenderers);
        for (std::uint32_t i = 0; i < kRenderers; ++i) {
            const jage::ecs::Entity e = bw.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
            const float x = -19.5f + static_cast<float>(i % kCols);
            const float y = -12.0f + static_cast<float>(i / kCols);
            bw.get<jage::scene::Transform>(e)->position = {x, y, 0};
            bw.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(bq, 0);
            bw.get<rn::MeshRenderer>(e)->material.id = kBenchMat;
            const std::uint64_t pb = bench_r.create_property_block();
            pbs[i] = pb;
            const float r = static_cast<float>(i % kCols) / static_cast<float>(kCols - 1);
            const float gr = static_cast<float>(i / kCols) / static_cast<float>(kRows - 1);
            const float bl = 1.0f - 0.5f * (r + gr);
            bench_r.property_block(pb)->set_color("_Color", {r, gr, bl, 1.0f});
            bw.get<rn::MaterialOverride>(e)->block = pb;
        }
        jage::scene::TransformSystem{}.update(bw);
        rn::RenderSettings brs;
        brs.width = 320; brs.height = 200; brs.msaa = 1; brs.post = false; brs.shadows = false;
        std::vector<std::uint8_t> bpx;
        // Warm up 2 frames
        for (int f = 0; f < 2; ++f) { bw.advance_tick(); JAGE_CHECK(bench_r.render_to_image(bw, brs, bpx, error)); }
        const rn::RenderStats st = bench_r.stats();
        const std::size_t mats_after = bench_r.materials().count();
        constexpr std::size_t kTimed = 10;
        std::vector<double> steady_ms(kTimed), dynamic_ms(kTimed);
        for (std::size_t f = 0; f < kTimed; ++f) {
            bw.advance_tick();
            const std::int64_t t0 = p::monotonic_ns();
            JAGE_CHECK(bench_r.render_to_image(bw, brs, bpx, error));
            steady_ms[f] = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        }
        for (std::size_t f = 0; f < kTimed; ++f) {
            const float phase = 0.05f * static_cast<float>(f + 1);
            for (std::uint32_t i = 0; i < kRenderers; ++i) {
                const float r = static_cast<float>(i % kCols) / static_cast<float>(kCols - 1);
                const float gr = static_cast<float>(i / kCols) / static_cast<float>(kRows - 1);
                bench_r.property_block(pbs[i])->set_color("_Color", {std::min(1.0f, r * (0.5f + phase)), gr, 1.0f - r, 1.0f});
            }
            bw.advance_tick();
            const std::int64_t t0 = p::monotonic_ns();
            JAGE_CHECK(bench_r.render_to_image(bw, brs, bpx, error));
            dynamic_ms[f] = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        }
        std::sort(steady_ms.begin(), steady_ms.end());
        std::sort(dynamic_ms.begin(), dynamic_ms.end());
        std::printf("    1000 renderers: visible=%u draws=%u buckets=%u derived=%u materials=%zu (+%zu) steady_median=%.3f ms dynamic_median=%.3f ms\n",
                    st.visible, st.draws, st.buckets, st.derived_materials, mats_after, mats_after - mats0, steady_ms[kTimed / 2], dynamic_ms[kTimed / 2]);
        JAGE_CHECK(st.visible == kRenderers && st.draws == 1 && st.buckets == 1 && st.derived_materials == 0 && mats_after == mats0);
        // Verify distinct corners of the 1,000-renderer grid actually drew different colours
        auto px_at = [&](std::uint32_t x, std::uint32_t y) -> std::array<std::uint8_t, 3> {
            const std::size_t off = (static_cast<std::size_t>(y) * brs.width + x) * 4u;
            return {bpx[off], bpx[off + 1], bpx[off + 2]};
        };
        const auto c_bl = px_at(45, 175), c_tr = px_at(275, 25);
        JAGE_CHECK(c_bl != c_tr);
        dev->wait_idle();
    }
    dev->wait_idle();
    (void)p::remove_directory(dir);
}

namespace {
class FailingGraphBufferDevice final : public jage::rhi::Device {
public:
    explicit FailingGraphBufferDevice(jage::rhi::Device& inner) : inner_(inner) {}
    bool fail_graph_buffer = false;
    bool hold_uploads = false, fail_map = false, refuse_large = false;
    std::uint32_t waits = 0, submissions = 0;
    std::uint64_t peak_upload = 0;

    const jage::rhi::Capabilities& capabilities() const noexcept override { return inner_.capabilities(); }
    bool validation() const noexcept override { return inner_.validation(); }
    bool supports_format(jage::rhi::Format f, std::uint32_t u) const noexcept override { return inner_.supports_format(f, u); }
    void begin_frame() override { inner_.begin_frame(); }
    void end_frame() override { inner_.end_frame(); }
    void reclaim_deferred() override { inner_.reclaim_deferred(); }
    std::uint64_t frame_index() const noexcept override { return inner_.frame_index(); }
    std::uint32_t frames_in_flight() const noexcept override { return inner_.frames_in_flight(); }
    jage::rhi::FrameStats frame_stats() const noexcept override { return inner_.frame_stats(); }
    jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& desc, std::span<const std::uint8_t> initial) override {
        if (fail_graph_buffer && desc.name == "graph-properties-instanced") return {};
        if (desc.name == "draw-buffer-upload") {
            peak_upload = std::max(peak_upload, desc.size);
            if (refuse_large && desc.size > (4u << 20)) return {};
        }
        return inner_.create_buffer(desc, initial);
    }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& desc, std::span<const std::uint8_t> initial) override { return inner_.create_texture(desc, initial); }
    bool clear_at_creation(jage::rhi::TextureHandle t, jage::rhi::ResourceState after) override { return inner_.clear_at_creation(t, after); }
    jage::rhi::SamplerHandle create_sampler(const jage::rhi::SamplerDesc& desc) override { return inner_.create_sampler(desc); }
    std::unique_ptr<jage::rhi::ShaderObject> create_shader(const jage::rhi::ShaderDesc& desc) override { return inner_.create_shader(desc); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& desc) override { return inner_.create_graphics_pipeline(desc); }
    jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& desc) override { return inner_.create_compute_pipeline(desc); }
    void keep_ahead(jage::rhi::PipelineHandle h) override { inner_.keep_ahead(h); }
    void keep_ahead(const jage::rhi::ShaderDesc& desc, std::unique_ptr<jage::rhi::ShaderObject> s) override { inner_.keep_ahead(desc, std::move(s)); }
    std::size_t kept_ahead() const noexcept override { return inner_.kept_ahead(); }
    jage::rhi::QueryPoolHandle create_query_pool(std::uint32_t n) override { return inner_.create_query_pool(n); }
    void destroy(jage::rhi::BufferHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::TextureHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::SamplerHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::PipelineHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::QueryPoolHandle h) override { inner_.destroy(h); }
    bool alive(jage::rhi::BufferHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::TextureHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::SamplerHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::PipelineHandle h) const noexcept override { return inner_.alive(h); }
    std::uint32_t bindless_index(jage::rhi::BufferHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::TextureHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::SamplerHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return inner_.bindless_alias(index, window); }
    std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) override { return inner_.bindless_alias_again(index, window); }
    void bindless_unalias(std::uint32_t a) override { inner_.bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_.bindless_window_release(w); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return inner_.bindless_free(window); }
    bool rebind_bindless(std::uint32_t index, jage::rhi::TextureHandle to) override { return inner_.rebind_bindless(index, to); }
    jage::rhi::TextureDesc texture_desc(jage::rhi::TextureHandle h) const noexcept override { return inner_.texture_desc(h); }
    std::uint64_t buffer_size(jage::rhi::BufferHandle h) const noexcept override { return inner_.buffer_size(h); }
    void* map(jage::rhi::BufferHandle h) override { return fail_map ? nullptr : inner_.map(h); }
    void unmap(jage::rhi::BufferHandle h) override { inner_.unmap(h); }
    jage::rhi::CommandList* create_command_list(jage::rhi::QueueType q, std::string_view n) override { return inner_.create_command_list(q, n); }
    void destroy_command_list(jage::rhi::CommandList* l) override { inner_.destroy_command_list(l); }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> l) override { ++submissions; return inner_.submit(q, l); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return hold_uploads ? 0 : inner_.completed_value(q); }
    std::uint64_t submitted_value(jage::rhi::QueueType q) const noexcept override { return inner_.submitted_value(q); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { ++waits; inner_.wait(q, v); }
    void queue_wait(jage::rhi::QueueType w, jage::rhi::QueueType s, std::uint64_t v) override { inner_.queue_wait(w, s, v); }
    void wait_idle() override { inner_.wait_idle(); }
    std::uint64_t gpu_errors() const noexcept override { return inner_.gpu_errors(); }
    std::uint64_t gpu_recovery_errors() const noexcept override { return inner_.gpu_recovery_errors(); }
    std::string lost_reason() const override { return inner_.lost_reason(); }
    jage::rhi::TimelineObjects timeline_objects() const override { return inner_.timeline_objects(); }
    std::vector<jage::rhi::MemoryUse> memory_by_name() const override { return inner_.memory_by_name(); }
    void set_frame_gpu_span_enabled(bool on) noexcept override { inner_.set_frame_gpu_span_enabled(on); }
    bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return inner_.frame_gpu_span(f, ns); }
    bool resolve_timestamps(jage::rhi::QueryPoolHandle p, std::span<std::uint64_t> out) override { return inner_.resolve_timestamps(p, out); }
    jage::rhi::SwapchainHandle create_swapchain(const jage::rhi::SwapchainDesc& d) override { return inner_.create_swapchain(d); }
    void resize_swapchain(jage::rhi::SwapchainHandle sc, std::uint32_t w, std::uint32_t h) override { inner_.resize_swapchain(sc, w, h); }
    void destroy_swapchain(jage::rhi::SwapchainHandle sc) override { inner_.destroy_swapchain(sc); }
    void set_vsync_count(jage::rhi::SwapchainHandle sc, std::uint32_t c) override { inner_.set_vsync_count(sc, c); }
    std::uint32_t vsync_count(jage::rhi::SwapchainHandle sc) const noexcept override { return inner_.vsync_count(sc); }
    jage::rhi::TextureHandle acquire_image(jage::rhi::SwapchainHandle sc) override { return inner_.acquire_image(sc); }
    std::uint32_t swapchain_quarter_turns(jage::rhi::SwapchainHandle sc) const noexcept override { return inner_.swapchain_quarter_turns(sc); }
    void present(jage::rhi::SwapchainHandle sc) override { inner_.present(sc); }
    bool set_present_time(jage::rhi::SwapchainHandle sc, std::int64_t ns) override { return inner_.set_present_time(sc, ns); }
    bool supports_external_images() const noexcept override { return inner_.supports_external_images(); }
    jage::rhi::TextureHandle import_external_image(void* b, jage::rhi::ExternalImageInfo& i) override { return inner_.import_external_image(b, i); }
    void release_external_images() override { inner_.release_external_images(); }
    jage::rhi::ExternalImageStats external_image_stats() const noexcept override { return inner_.external_image_stats(); }
    void prepare_external_image_draw(jage::rhi::Format c, std::uint32_t s) override { inner_.prepare_external_image_draw(c, s); }
    std::string pipeline_cache_directory() const override { return inner_.pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_.pipeline_cache_flush(); }

private:
    jage::rhi::Device& inner_;
};
}  // namespace

JAGE_TEST(runtime, bounded_draw_uploads_do_not_starve_other_draws_or_replay_a_failed_write) {
    namespace r = jage::rhi;
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    dd.frames_in_flight = 2;
    auto raw = r::create_device(dd);
    JAGE_CHECK(raw != nullptr);
    if (!raw) return;
    FailingGraphBufferDevice dev(*raw);
    rn::Renderer renderer(dev);
    constexpr std::uint32_t kBytes = (4u << 20) + 16;
    const auto big = renderer.create_draw_buffer("big", kBytes / 4, 4);
    const auto small = renderer.create_draw_buffer("small", 4, 4);
    const std::uint8_t word[] = {4, 3, 2, 1};
    dev.begin_frame();
    dev.hold_uploads = true;
    for (unsigned i = 0; i < 4; ++i) {
        JAGE_CHECK(renderer.set_draw_buffer_data(small, i, word, true));
        JAGE_CHECK(renderer.apply_staged_draw_buffers());
    }
    JAGE_CHECK(dev.waits == 0);
    dev.hold_uploads = false;
    dev.fail_map = true;
    JAGE_CHECK(!renderer.set_draw_buffer_data(small, 0, word));
    JAGE_CHECK(!renderer.has_staged_draw_buffers());
    dev.fail_map = false;
    const auto before = dev.submissions;
    JAGE_CHECK(renderer.apply_staged_draw_buffers() && dev.submissions == before);
    dev.refuse_large = true;
    const std::vector<std::uint8_t> data(kBytes, 7);
    JAGE_CHECK(renderer.set_draw_buffer_data(big, 0, data, true));
    JAGE_CHECK(renderer.apply_staged_draw_buffers() && dev.submissions >= before + 2);
    JAGE_CHECK(dev.peak_upload <= (4u << 20));
    JAGE_CHECK(renderer.draw_upload_memory().queued_capacity == 0);
    JAGE_CHECK(renderer.set_draw_buffer_data(small, 0, word, true));
    JAGE_CHECK(renderer.apply_staged_draw_buffers() && !renderer.has_staged_draw_buffers());
    dev.end_frame();
    for (unsigned i = 0; i < 16; ++i) {
        dev.begin_frame();
        JAGE_CHECK(renderer.set_draw_buffer_data(small, 0, word, true));
        JAGE_CHECK(renderer.apply_staged_draw_buffers());
        dev.end_frame();
    }
    const auto kept = renderer.draw_upload_memory();
    JAGE_CHECK(kept.queued_capacity == 0 && kept.upload_capacity <= 6 * 256);
}

namespace {
std::uint32_t color_graph_material(rn::Renderer& renderer, const std::string& dir) {
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("block_color_graph", jage::shadergraph::TargetMaterial::Unlit);
    std::string p_col, n_col, gerr;
    JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "color", "Color", "_Color", p_col, gerr));
    jage::core::json::Object prop_opt;
    prop_opt.emplace_back("property", jage::core::json::Value(p_col));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, jage::core::json::Value(std::move(prop_opt)), n_col, gerr));
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, n_col, 0, base_block, 0, gerr));
    JAGE_CHECK(jage::shadergraph::save_graph(p::join(dir, "block_color.shadergraph.json"), g, gerr));
    jage::core::json::Object props;
    props.emplace_back("_Color", jage::core::json::Value(jage::core::json::Array{
        jage::core::json::Value(0.2), jage::core::json::Value(0.8), jage::core::json::Value(0.2), jage::core::json::Value(1.0)}));
    jage::core::json::Object root;
    root.emplace_back("format", jage::core::json::Value("jage-material"));
    root.emplace_back("version", jage::core::json::Value(2));
    root.emplace_back("name", jage::core::json::Value("BlockColor"));
    root.emplace_back("shader", jage::core::json::Value("ShaderGraph"));
    root.emplace_back("graph", jage::core::json::Value("block_color.shadergraph.json"));
    root.emplace_back("properties", jage::core::json::Value(std::move(props)));
    std::vector<std::string> issues;
    const std::uint32_t base_idx = rn::load_graph_material(renderer.materials(), renderer.textures(), "block/base", jage::core::json::Value(std::move(root)), dir, {}, issues);
    JAGE_CHECK(base_idx != 0xFFFFFFFFu && issues.empty());
    return base_idx;
}

class GraphPropertyDevice final : public jage::rhi::testing::ForwardingDevice {
    using Buffer = jage::rhi::BufferHandle;
    const jage::rhi::Capabilities native_caps_;
    std::mutex mutex_;
    std::vector<Buffer> uploads_, readers_;
    Buffer current_{};

public:
    GraphPropertyDevice(std::unique_ptr<jage::rhi::Device> d, jage::rhi::Capabilities caps)
        : ForwardingDevice(std::move(d), "graph-properties"), native_caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return native_caps_; }
    unsigned creates = 0, writes = 0, overwrites = 0, early_destroys = 0;
    std::uint64_t largest = 0;

    Buffer create_buffer(const jage::rhi::BufferDesc& desc, std::span<const std::uint8_t> data) override {
        const Buffer b = ForwardingDevice::create_buffer(desc, data);
        if (desc.name == "graph-properties-instanced") {
            const std::lock_guard lock(mutex_);
            uploads_.push_back(b);
            largest = std::max(largest, desc.size);
            ++creates;
        }
        return b;
    }
    void* map(Buffer b) override {
        {
            const std::lock_guard lock(mutex_);
            if (std::ranges::find(uploads_, b) != uploads_.end()) {
                current_ = b;
                ++writes;
                if (std::ranges::find(readers_, b) != readers_.end()) ++overwrites;
            }
        }
        return ForwardingDevice::map(b);
    }
    using ForwardingDevice::destroy;
    void destroy(Buffer b) override {
        {
            const std::lock_guard lock(mutex_);
            if (std::ranges::find(readers_, b) != readers_.end()) ++early_destroys;
            std::erase(uploads_, b);
        }
        ForwardingDevice::destroy(b);
    }
    void hold_reader() {
        const std::lock_guard lock(mutex_);
        JAGE_CHECK(current_.valid());
        readers_.push_back(current_);
    }
    void release_readers() {
        const std::lock_guard lock(mutex_);
        readers_.clear();
    }
};
}  // namespace

JAGE_TEST(runtime, graph_property_blocks_keep_cube_colors_until_the_frame_completes) {
    namespace r = jage::rhi;
    auto native = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(native, "graph property blocks")) return;
    const auto caps = native->capabilities();
    GraphPropertyDevice dev(std::move(native), caps);
    const unsigned flight = dev.frames_in_flight();
    rn::Renderer renderer(dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    const jage::test::TempDir dir("graph-blocks");
    const auto material = color_graph_material(renderer, dir.path());
    if (material == rn::MaterialStore::kNoMaterial) return;
    renderer.bind_material(1, material);
    renderer.bind_mesh(2, renderer.meshes().add_primitive("blocks/cube", rn::make_cube(1)));
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
    world.get<rn::Camera>(camera)->orthographic = true;
    world.get<rn::Camera>(camera)->ortho_size = 1;
    world.get<rn::Camera>(camera)->clear_flags = rn::CameraClearFlags::SolidColor;
    const sc::Color colors[] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
    jage::ecs::Entity cubes[3]{};
    const auto paint = [&](unsigned i) {
        const auto block = renderer.create_property_block();
        renderer.property_block(block)->set_color("_Color", colors[i]);
        world.get<rn::MaterialOverride>(cubes[i])->block = block;
        std::uint32_t slot = 0;
        JAGE_CHECK(renderer.resolve_material_override(material, block, slot) == material && slot != 0);
        return slot;
    };
    std::uint32_t slots[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        cubes[i] = world.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
        world.get<jage::scene::Transform>(cubes[i])->position = {2 * static_cast<float>(i) - 2, 0, 0};
        world.get<rn::MeshRenderer>(cubes[i])->mesh.id = 2;
        world.get<rn::MeshRenderer>(cubes[i])->material.id = 1;
        slots[i] = paint(i);
    }
    jage::scene::TransformSystem{}.update(world);
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 96; settings.height = 32; settings.msaa = 1; settings.post = false; settings.shadows = false;
    constexpr unsigned gaps[] = {1, 2, 3, 4, 6, 30, 31};
    std::vector<std::uint64_t> pictures(std::max(std::ranges::max(gaps) + 1, flight));
    for (auto& target : pictures) target = renderer.create_render_texture("blocks", settings.width, settings.height);
    const auto draw = [&](unsigned i) {
        world.get<rn::Camera>(camera)->target_texture.id = pictures[i];
        world.advance_tick();
        JAGE_CHECK(renderer.render_camera(world, camera, settings));
    };
    dev.begin_frame();
    draw(0);
    dev.end_frame();
    dev.wait_idle();
    JAGE_CHECK(dev.writes == 1 && dev.creates == 1);

    const auto run = [&](unsigned gap, bool move_base, bool grow) {
        const unsigned frames = std::max(gap + 1, flight);
        const auto before = dev.largest;
        const unsigned overwrites = dev.overwrites, destroys = dev.early_destroys;
        unsigned idle_writes = 0, idle_creates = 0;
        std::uint64_t held = 0;
        for (unsigned i = 0; i < frames; ++i) {
            dev.begin_frame();
            // Hold the final full flight, including the frame that changes the layout.
            if (i == frames - flight) {
                dev.wait_idle();
                held = dev.submitted_value(r::QueueType::Graphics) + 1;
                JAGE_CHECK(hold_graphics_queue(dev));
            }
            const unsigned left = frames - i - 1;
            const bool change = left % gap == 0;
            if (change && !(grow && left == 0)) {
                for (unsigned k : {0u, 1u}) JAGE_CHECK(renderer.destroy_property_block(world.get<rn::MaterialOverride>(cubes[k])->block));
                const auto red = paint(0), green = paint(1);
                JAGE_CHECK(red == slots[1] && green == slots[0]);
                slots[0] = red;
                slots[1] = green;
            }
            if (move_base && left == 0) {
                auto& store = renderer.materials();
                const auto words = store.graph_upload_words().size();
                const std::vector<std::uint32_t> extra(grow ? static_cast<std::size_t>(before / 4) : 4u, 0u);
                const std::string shader(store.shader_of(material));
                JAGE_CHECK(store.add_graph("extra/" + std::to_string(gap) + (grow ? "/large" : ""), {}, shader, false, false, extra, {}) != rn::MaterialStore::kNoMaterial);
                JAGE_CHECK(store.graph_upload_words().size() == words + extra.size());
            }
            const unsigned mapped = dev.writes, created = dev.creates;
            draw(i);
            if (change) JAGE_CHECK(dev.writes == mapped + 1);
            else { idle_writes += dev.writes - mapped; idle_creates += dev.creates - created; }
            if (held != 0) dev.hold_reader();
            dev.end_frame();
        }
        const bool behind = dev.submitted_value(r::QueueType::Graphics) >= held && dev.completed_value(r::QueueType::Graphics) < held;
        release_graphics_queue(dev);
        dev.wait_idle();
        dev.release_readers();
        unsigned wrong = 0;
        for (unsigned i = 0; i < frames; ++i) {
            jage::assets::Image image;
            if (!renderer.read_render_texture(pictures[i], image)) { JAGE_CHECK(false); continue; }
            const auto* row = reinterpret_cast<const float*>(image.pixels.data()) + (image.height / 2) * image.width * 4;
            bool right = true;
            for (unsigned k = 0; k < 3; ++k) {
                const float* centre = row + (16 + 32 * k) * 4;
                for (unsigned c = 0; c < 3; ++c) right = right && (c == k ? centre[c] > 0.5f : centre[c] < 0.1f);
            }
            if (!right) ++wrong;
        }
        std::printf("    graph blocks gap=%u base=%s held=%u frames=%u wrong=%u overwritten=%u destroyed=%u idle_writes=%u idle_creates=%u creates=%u capacity=%llu\n",
                    gap, grow ? "grow" : move_base ? "move" : "fixed", behind ? flight : 0u, frames, wrong, dev.overwrites - overwrites,
                    dev.early_destroys - destroys, idle_writes, idle_creates, dev.creates, static_cast<unsigned long long>(dev.largest));
        JAGE_CHECK(behind && wrong == 0 && dev.overwrites == overwrites && dev.early_destroys == destroys);
        JAGE_CHECK(idle_writes == 0 && idle_creates == 0);
        if (grow) JAGE_CHECK(dev.largest > before);
        else JAGE_CHECK(dev.creates <= flight);
    };
    for (bool move : {false, true}) for (unsigned gap : gaps) run(gap, move, false);
    run(3, true, true);
    JAGE_CHECK(dev.gpu_errors() == 0);
}

// When the per-instance ShaderGraph override ring buffer fails to allocate, instances draw with the base material's values and emit one Error.
JAGE_TEST(runtime, graph_property_buffer_allocation_failure_falls_back_to_base_material_and_emits_one_error) {
    std::unique_ptr<jage::rhi::Device> raw_dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(raw_dev, "runtime renderer")) return;
    FailingGraphBufferDevice dev(*raw_dev);
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));

    const jage::test::TempDir dir_tmp_12("runtime-graph-pb-oom", false);
    const std::string& dir = dir_tmp_12.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::uint32_t base_idx = color_graph_material(renderer, dir);
    constexpr std::uint64_t kMat = 0x1385000000009001ull;
    renderer.bind_material(kMat, base_idx);

    const std::uint64_t quad = renderer.create_mesh("oom-quad");
    rn::DynamicMesh* dm = renderer.dynamic_mesh(quad);
    JAGE_CHECK(dm != nullptr);
    const std::array<sc::Vec3, 4> pos{{{-1.0f, -1.0f, 0}, {1.0f, -1.0f, 0}, {1.0f, 1.0f, 0}, {-1.0f, 1.0f, 0}}};
    const std::array<sc::Vec3, 4> nrm{{{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}}};
    const std::array<sc::Vec2, 4> uvs{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    const std::array<std::uint32_t, 6> idx{{0, 1, 2, 0, 2, 3}};
    JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_uvs(0, uvs) && dm->set_indices(idx));
    dm->recalculate_bounds();

    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 0, 5};
    w.get<rn::Camera>(cam)->orthographic = true;
    w.get<rn::Camera>(cam)->ortho_size = 1.5f;
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
    const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer, rn::MaterialOverride>();
    w.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(quad, 0);
    w.get<rn::MeshRenderer>(e)->material.id = kMat;
    jage::scene::TransformSystem{}.update(w);

    rn::RenderSettings rs;
    rs.width = 64; rs.height = 64; rs.msaa = 1; rs.post = false; rs.shadows = false;
    std::vector<std::uint8_t> base_rgba;
    JAGE_CHECK(renderer.render_to_image(w, rs, base_rgba, error));

    w.advance_tick();
    const std::uint64_t pb = renderer.create_property_block();
    renderer.property_block(pb)->set_color("_Color", {0.9f, 0.1f, 0.1f, 1.0f});
    w.get<rn::MaterialOverride>(e)->block = pb;

    struct Capture {
        std::vector<std::string> errors;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "renderer") static_cast<Capture*>(u)->errors.emplace_back(d.message);
        }
    } cap;
    void* prev_u = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_u);
    jage::core::set_diagnostic_sink(&Capture::sink, &cap);

    dev.fail_graph_buffer = true;
    std::vector<std::uint8_t> fail1, fail2;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, rs, fail1, error));
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, rs, fail2, error));
    jage::core::set_diagnostic_sink(prev, prev_u);

    const std::size_t mid = (static_cast<std::size_t>(32) * 64 + 32) * 4u;
    std::printf("    base=(%u,%u,%u) fail1=(%u,%u,%u) errors=%zu\n",
                base_rgba[mid], base_rgba[mid + 1], base_rgba[mid + 2],
                fail1[mid], fail1[mid + 1], fail1[mid + 2], cap.errors.size());
    JAGE_CHECK(fail1 == base_rgba && fail2 == base_rgba);
    JAGE_CHECK(cap.errors.size() == 1);
    JAGE_CHECK(raw_dev->gpu_errors() == 0);

    // Recovery: once allocation succeeds, the per-instance red override draws
    dev.fail_graph_buffer = false;
    std::vector<std::uint8_t> recovered;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, rs, recovered, error));
    JAGE_CHECK(recovered != base_rgba && recovered[mid] > recovered[mid + 1] + 100);
    JAGE_CHECK(renderer.destroy_property_block(pb));
    raw_dev->wait_idle();
    (void)p::remove_directory(dir);
}

// 1,000 uploads of 1 KiB without a completed copy pack into shared staging buffers near 1 MiB and never wait at the 64 MiB cap (manual 15).
JAGE_TEST(runtime, a_thousand_small_uploads_without_a_completed_copy_pack_near_one_mib_without_waiting) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    constexpr std::uint32_t kWidth = 64, kHeight = 4, kDepth = 1;  // 1 KiB of texels and 1 KiB staged (256-byte row pitch x 4 rows)
    constexpr std::size_t kUploads = 1000;
    constexpr std::uint64_t kExpectedMax = std::uint64_t{2} << 20;
    const auto held_staging = [&] {
        std::uint64_t bytes = 0;
        for (const r::MemoryUse& m : dev->memory_by_name())
            if (m.name == "texture-staging" || m.name == "texture-staging-reused" || m.name == "volume-staging") bytes += m.bytes;
        return bytes;
    };
    std::uint64_t peak = 0;
    std::size_t added = 0;
    LayerMessages layer;
    {
        rn::TextureStore store(*dev);
        const std::vector<std::uint8_t> texels(std::size_t{kWidth} * kHeight * kDepth * 4, 0x3cu);
        dev->begin_frame();
        const bool held = hold_graphics_queue(*dev);
        r::CommandList* first = dev->create_command_list(r::QueueType::Graphics, "small-load-held");
        first->begin();
        first->end();
        r::CommandList* first_lists[] = {first};
        (void)dev->submit(r::QueueType::Graphics, first_lists);
        dev->destroy_command_list(first);
        const std::int64_t held_at = p::monotonic_ns();
        const std::uint64_t errors_before = dev->gpu_errors();
        std::atomic<bool> loaded{false};
        std::int64_t waited_at = 0, ended_at = 0;
        std::thread releaser([&] {
            if (!held) return;
            while (!loaded.load(std::memory_order_acquire)) {
                if (dev->frame_stats().gpu_waits > 0) { waited_at = p::monotonic_ns(); break; }
                if (dev->gpu_errors() != errors_before) { ended_at = p::monotonic_ns(); break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            release_graphics_queue(*dev);
        });
        for (std::size_t i = 0; i < kUploads; ++i) {
            if (store.add_volume("test/small-" + std::to_string(i), kWidth, kHeight, kDepth, texels, false) != 0) ++added;
        }
        peak = held_staging();
        loaded.store(true, std::memory_order_release);
        releaser.join();
        const rn::TextureStore::StagingStats st = store.staging_stats();
        const std::uint32_t gpu_waits = dev->frame_stats().gpu_waits;
        const double held_s = static_cast<double>(p::monotonic_ns() - held_at) / 1e9;
        std::printf("    %zu uploads of 1 KiB with queue held (%.3f s): %zu added, staging peak %.2f MiB (%llu bytes) in %llu buffers, %llu cap waits, %u frame gpu waits\n",
                    kUploads, held_s, added, static_cast<double>(st.peak) / 1048576.0, static_cast<unsigned long long>(st.peak),
                    static_cast<unsigned long long>(st.buffers), static_cast<unsigned long long>(st.waits), gpu_waits);
        if (ended_at != 0)
            std::printf("    FAIL the hook's hold ended by the GPU's timeout after %.1f s\n", static_cast<double>(ended_at - held_at) / 1e9);
        JAGE_CHECK(held && ended_at == 0 && waited_at == 0);
        JAGE_CHECK(added == kUploads && st.waits == 0 && gpu_waits == 0 && st.peak <= kExpectedMax);
        dev->end_frame();
        dev->wait_idle();
    }
    JAGE_CHECK((dev->memory_by_name().empty() || peak <= kExpectedMax) && layer.count.load() == 0);
}

// After a load fills the 64 MiB pool with completed 1 MiB buffers, 1,000 small 1 KiB uploads with the queue held evict large buffers
// for small packing buffers rather than stranding 1 MiB buffers and waiting at the cap (manual 15).
JAGE_TEST(runtime, small_uploads_after_filling_the_pool_with_large_buffers_never_wait) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    constexpr std::uint32_t kLargeW = 512, kLargeH = 512, kLargeD = 1;  // 1 MiB per volume
    constexpr std::size_t kLargeCount = 64;                              // fills 64 MiB cap
    constexpr std::uint32_t kSmallW = 64, kSmallH = 4, kSmallD = 1;     // 1 KiB staged per volume
    constexpr std::size_t kSmallCount = 1000;
    LayerMessages layer;
    {
        rn::TextureStore store(*dev);
        const std::vector<std::uint8_t> large_texels(std::size_t{kLargeW} * kLargeH * kLargeD * 4, 0x5au);
        const std::vector<std::uint8_t> small_texels(std::size_t{kSmallW} * kSmallH * kSmallD * 4, 0x3cu);
        // Fill the pool to the 64 MiB cap with 64 concurrent 1 MiB uploads, then let them all complete.
        dev->begin_frame();
        const bool held1 = hold_graphics_queue(*dev);
        r::CommandList* first1 = dev->create_command_list(r::QueueType::Graphics, "large-fill-held");
        first1->begin();
        first1->end();
        r::CommandList* first1_lists[] = {first1};
        (void)dev->submit(r::QueueType::Graphics, first1_lists);
        dev->destroy_command_list(first1);
        std::size_t large_added = 0;
        for (std::size_t i = 0; i < kLargeCount; ++i) {
            if (store.add_volume("test/fill-large-" + std::to_string(i), kLargeW, kLargeH, kLargeD, large_texels, false) != 0) ++large_added;
        }
        if (held1) release_graphics_queue(*dev);
        dev->end_frame();
        dev->wait_idle();
        const rn::TextureStore::StagingStats after_fill = store.staging_stats();
        JAGE_CHECK(held1 && large_added == kLargeCount && after_fill.bytes == (std::uint64_t{64} << 20) && after_fill.waits == 0);

        // With 64 free 1 MiB buffers at the cap, hold the queue and submit 1,000 uploads of 1 KiB.
        dev->begin_frame();
        const bool held2 = hold_graphics_queue(*dev);
        r::CommandList* first2 = dev->create_command_list(r::QueueType::Graphics, "small-after-large-held");
        first2->begin();
        first2->end();
        r::CommandList* first2_lists[] = {first2};
        (void)dev->submit(r::QueueType::Graphics, first2_lists);
        dev->destroy_command_list(first2);
        const std::int64_t held_at = p::monotonic_ns();
        const std::uint64_t errors_before = dev->gpu_errors();
        std::atomic<bool> loaded{false};
        std::int64_t waited_at = 0, ended_at = 0;
        std::thread releaser([&] {
            if (!held2) return;
            while (!loaded.load(std::memory_order_acquire)) {
                if (dev->frame_stats().gpu_waits > 0) { waited_at = p::monotonic_ns(); break; }
                if (dev->gpu_errors() != errors_before) { ended_at = p::monotonic_ns(); break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            release_graphics_queue(*dev);
        });
        std::size_t small_added = 0;
        for (std::size_t i = 0; i < kSmallCount; ++i) {
            if (store.add_volume("test/after-large-small-" + std::to_string(i), kSmallW, kSmallH, kSmallD, small_texels, false) != 0) ++small_added;
        }
        loaded.store(true, std::memory_order_release);
        releaser.join();
        const rn::TextureStore::StagingStats st = store.staging_stats();
        const std::uint32_t gpu_waits = dev->frame_stats().gpu_waits;
        const double held_s = static_cast<double>(p::monotonic_ns() - held_at) / 1e9;
        std::printf("    %zu small uploads after %zu free 1 MiB buffers (%.3f s): %zu added, pool %.2f MiB (peak %.2f MiB), %llu cap waits, %u frame gpu waits\n",
                    kSmallCount, kLargeCount, held_s, small_added, static_cast<double>(st.bytes) / 1048576.0,
                    static_cast<double>(st.peak) / 1048576.0, static_cast<unsigned long long>(st.waits), gpu_waits);
        JAGE_CHECK(held2 && ended_at == 0 && waited_at == 0);
        JAGE_CHECK(small_added == kSmallCount && st.waits == 0 && gpu_waits == 0 && st.bytes <= (std::uint64_t{64} << 20));
        dev->end_frame();
        dev->wait_idle();
    }
    JAGE_CHECK(layer.count.load() == 0);
}

JAGE_TEST(runtime, cull_sync_clears_foreign_local_list_across_100_frames_and_knows_local_submeshes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-foreign-local-sync", true);
    if (!jage::test::require_graphics_device(dev, "cull sync foreign local list test")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t local_mesh = jage::core::script_local_id(7);
    renderer.note_local_object(local_mesh);
    // an own unbound submesh resolves to the parent ordinal and is never misreported as foreign
    const std::uint64_t own_sub = rn::Renderer::submesh_id(local_mesh, 2);
    JAGE_CHECK(renderer.is_known_local(local_mesh) && renderer.is_known_local(own_sub));
    const std::uint64_t foreign_mesh = jage::core::script_local_id(999999);
    JAGE_CHECK(!renderer.is_known_local(foreign_mesh));

    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 0, 5};
    w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
    const jage::ecs::Entity mover = w.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(mover)->mesh.id = foreign_mesh;

    struct Capture {
        int foreign_warnings = 0, missing_warnings = 0;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            if (d.severity != jage::core::Severity::Warning) return;
            auto& c = *static_cast<Capture*>(u);
            if (d.message.find("from another process") != std::string::npos) ++c.foreign_warnings;
            if (d.message.find("assets.manifest.json") != std::string::npos) ++c.missing_warnings;
        }
    } cap;
    void* prev_u = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_u);
    jage::core::set_diagnostic_sink(&Capture::sink, &cap);

    rn::RenderSettings rs;
    rs.width = 32; rs.height = 32; rs.msaa = 1; rs.post = false; rs.shadows = false;
    std::vector<std::uint8_t> rgba;
    for (int f = 0; f < 100; ++f) {
        w.advance_tick();
        w.get<jage::scene::Transform>(mover)->position = {static_cast<float>(f) * 0.01f, 0.0f, 0.0f};
        jage::scene::TransformSystem{}.update(w);
        JAGE_CHECK(renderer.render_to_image(w, rs, rgba, error));
        JAGE_CHECK(renderer.cull_foreign_local_entries() <= 1);
    }
    renderer.warn_foreign_local(own_sub, "MeshRenderer.mesh", "mesh");
    JAGE_CHECK(cap.foreign_warnings == 1 && cap.missing_warnings == 0);
    // an own id nothing is bound to is no news; once the scripts' objects are released the standing renderer names a foreign one
    w.advance_tick();
    w.get<rn::MeshRenderer>(mover)->mesh.id = local_mesh;
    JAGE_CHECK(renderer.render_to_image(w, rs, rgba, error) && renderer.render_to_image(w, rs, rgba, error));
    JAGE_CHECK(cap.foreign_warnings == 1 && renderer.stats().cull_compared == 0);
    renderer.release_script_objects();
    JAGE_CHECK(renderer.render_to_image(w, rs, rgba, error));
    jage::core::set_diagnostic_sink(prev, prev_u);
    JAGE_CHECK(cap.foreign_warnings == 2 && cap.missing_warnings == 0);
    dev->wait_idle();
}

// A decision that waits for assets (the start's release) tests the world first: ids written after the last extract are awaited at
// once, without a frame.
JAGE_TEST(runtime, await_world_hands_the_ids_written_since_the_last_extract_to_the_awaiter) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000015f8ull, kMaterial = 0x5e1ea5e0000015f9ull;
    JAGE_CHECK(r.frame());
    (void)r.renderer_entity(kMesh, kMaterial);
    r.renderer->await_world(r.world);
    std::printf("    wanted by await_world without a frame: %zu, pending %zu\n", r.wanted.size(), r.renderer->await_counts().pending);
    JAGE_CHECK(r.wanted.size() == 2 && r.renderer->await_counts().pending == 2);
    r.renderer->await_world(r.world);
    JAGE_CHECK(r.wanted.size() == 2);
}

// Assets.Bind's pins: a release frees no pinned asset, a pin taken while a release waits keeps it, a chunk-owned pinned asset outlives
// its chunk, two pins on one id hold until both go, and a release that keeps pinned assets no entity names says how many.
JAGE_TEST(runtime, a_pinned_asset_outlives_releases_until_its_last_pin_goes) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000015c0ull, kListed = 0x5e1ea5e0000015c1ull, kChunk = 0x5e1ea5e0000015c2ull;
    r.bind_test_mesh(kMesh);
    r.bind_test_mesh(kListed);
    r.renderer->bind_mesh(kChunk, r.renderer->meshes().add_primitive("await/chunk", rn::make_cube(1)));
    r.renderer->own_asset(kChunk, rn::Renderer::AssetOwner::Streamed, {"await/chunk"});
    // two handles on kMesh
    r.renderer->pin_asset(kMesh);
    r.renderer->pin_asset(kMesh);
    r.renderer->pin_asset(kChunk);
    r.release_all();
    // a pin taken while the release waits for its frame start
    r.renderer->pin_asset(kListed);
    JAGE_CHECK(r.frame());
    const std::uint64_t chunk_ids[1] = {kChunk};
    (void)r.renderer->release_streamed_assets(chunk_ids);
    const bool kept = r.renderer->bound_mesh(kMesh) != 0 && r.renderer->bound_mesh(kListed) != 0 && r.renderer->bound_mesh(kChunk) != 0;
    const std::size_t named = static_cast<std::size_t>(std::count_if(r.warnings.begin(), r.warnings.end(), [](const std::string& w) { return w.find("Assets.Bind pins them") != std::string::npos; }));
    std::printf("    pinned through a release, a waiting release and the chunk's release: %d; Warnings naming the pins %zu\n", kept ? 1 : 0, named);
    JAGE_CHECK(kept && named == 1);
    for (const std::string& w : r.warnings) if (w.find("Assets.Bind pins them") != std::string::npos) std::printf("    %s\n", w.c_str());
    // one of two handles goes: still kept; the second goes: the next release frees it
    r.renderer->unpin_asset(kMesh);
    r.release_all();
    JAGE_CHECK(r.frame() && r.renderer->bound_mesh(kMesh) != 0);
    r.renderer->unpin_asset(kMesh);
    r.renderer->unpin_asset(kListed);
    r.renderer->unpin_asset(kChunk);
    r.release_all();
    JAGE_CHECK(r.frame());
    std::printf("    after the last pins went: mesh %u, listed %u, chunk-owned %u, pins %zu\n", r.renderer->bound_mesh(kMesh), r.renderer->bound_mesh(kListed), r.renderer->bound_mesh(kChunk), r.renderer->pinned_assets());
    JAGE_CHECK(r.renderer->bound_mesh(kMesh) == 0 && r.renderer->bound_mesh(kListed) == 0 && r.renderer->pinned_assets() == 0);
}

// The extract's cost with the renderer's gate over 100,000 instances, cases (a) to (d) of manual 15, "Assets code names": before (no
// gate) and after, five runs of 30 frames each, alternating; the run medians are printed. Tables: 4,096 of each, 320 run-time.
JAGE_TEST(runtime, bench_the_asset_gate_over_100000_instances) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const bool san = jage::test::sanitized();
    const int kInstances = san ? 2000 : 100000, kWithheld = san ? 20 : 1000, kRuns = san ? 1 : 5, kFrames = san ? 3 : 30;
    constexpr int kCases = 5;
    const std::uint32_t mesh_index = r.renderer->meshes().add_primitive("bench/mesh", rn::make_cube(2));
    r.scene_material(0x5e1ea5e000200001ull, "bench/material", "bench/texture");
    const std::uint32_t material_index = r.renderer->bound_material(0x5e1ea5e000200001ull);
    for (std::uint64_t k = 1; k <= 4096; ++k) { r.renderer->bind_mesh(0x5e1ea5e000100000ull + k, mesh_index); r.renderer->bind_material(0x5e1ea5e000200000ull + k, material_index); }
    for (int k = 0; k < 256; ++k) (void)r.renderer->create_mesh("bench/run-time mesh");
    for (int k = 0; k < 64; ++k) (void)r.renderer->create_material("bench/run-time material", rn::RuntimeMaterial{});
    rn::AssetGate& gate = r.renderer->asset_gate();
    const char* names[kCases] = {"(a) rebuilt for transforms, all bound", "(b) the same, 1,000 rows withheld", "(b) withheld, the gate version moving each frame", "(c) MeshRenderer column moved", "(d) a row per chunk enabled or disabled"};
    for (int c = 0; c < kCases; ++c) {
        std::vector<double> runs[2];
        std::size_t chunks = 0, withheld = 0, lookups = 0;
        for (int run = 0; run < kRuns * 2; ++run) {
            const bool gated = (run & 1) != 0;
            jage::ecs::World w;
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::scene::LocalToWorld>(), jage::ecs::type_id<rn::MeshRenderer>()};
            for (int i = 0; i < kInstances; ++i) {
                const jage::ecs::Entity e = w.create(types);
                w.get<jage::scene::Transform>(e)->position = {static_cast<float>(i % 317), 0, static_cast<float>(i / 317)};
                rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
                const bool held = (c == 1 || c == 2) && i % (kInstances / kWithheld) == 0;
                mr->mesh.id = held ? 0x5e1ea5e000300000ull + static_cast<std::uint64_t>(i) : 0x5e1ea5e000100001ull + static_cast<std::uint64_t>(i % 64);
                mr->material.id = 0x5e1ea5e000200001ull + static_cast<std::uint64_t>(i % 64);
            }
            w.advance_tick();
            rn::Extractor ex;
            std::uint64_t version = 1;
            ex.set_asset_gate(gated ? &gate : nullptr, version);
            std::vector<rn::ExtractedInstance> inst;
            std::vector<rn::ExtractedLight> lights;
            rn::ExtractedCamera cam;
            (void)ex.extract(w, inst, lights, cam);
            jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            std::vector<jage::ecs::Entity> one_per_chunk;
            for (jage::ecs::ChunkView& v : q.chunks()) one_per_chunk.push_back(v.entities()[0]);
            chunks = one_per_chunk.size();
            std::vector<double> frames;
            for (int f = 0; f < kFrames; ++f) {
                w.advance_tick();
                if (c == 4) { for (const jage::ecs::Entity e : one_per_chunk) w.set_enabled(e, !w.enabled(e)); }
                if (gated && c == 2) ex.set_asset_gate(&gate, ++version);
                for (jage::ecs::ChunkView& v : q.chunks()) v.mark_changed(c == 3 ? jage::ecs::type_id<rn::MeshRenderer>() : jage::ecs::type_id<jage::scene::LocalToWorld>());
                const std::int64_t t0 = jage::platform::monotonic_ns();
                const rn::ExtractStats s = ex.extract(w, inst, lights, cam);
                frames.push_back(static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6);
                JAGE_CHECK(s.rebuilt_chunks == s.chunks);
                if (gated) { withheld = s.withheld; lookups += s.lookups; }
            }
            std::sort(frames.begin(), frames.end());
            runs[gated ? 1 : 0].push_back(frames[frames.size() / 2]);
        }
        const auto span = [](std::vector<double> v) { std::sort(v.begin(), v.end()); char b[64]; std::snprintf(b, sizeof b, "%.3f to %.3f ms (median %.3f)", v.front(), v.back(), v[v.size() / 2]); return std::string(b); };
        std::printf("    %s, %zu chunks: before %s, after %s, withheld %zu, lookups %zu\n", names[c], chunks, span(runs[0]).c_str(), span(runs[1]).c_str(), withheld, lookups);
        JAGE_CHECK((c != 1 && c != 2) || withheld == static_cast<std::size_t>(kWithheld));
    }
}

JAGE_TEST(runtime, a_query_destroying_a_whole_held_archetype_leaves_no_held_entry) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    jage::ecs::World world;
    constexpr std::uint64_t kGroup = 0x1723;
    const std::size_t held_before = rn::Renderer::global_held_entities();
    std::vector<jage::ecs::Entity> held;
    for (int i = 0; i < 600; ++i) {
        held.push_back(world.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::MeshRenderer>());
        renderer.hold_entity_group(world.id(), held.back().id(), kGroup);
    }
    JAGE_CHECK(rn::Renderer::global_held_entities() == held_before + held.size() && renderer.is_group_held(kGroup));
    jage::ecs::QueryDesc d;
    d.all = {jage::ecs::type_id<rn::MeshRenderer>()};
    d.include_disabled = true;
    jage::ecs::Query q(world, d);
    JAGE_CHECK(q.destroy_entities() == held.size() && world.entity_count() == 0);
    std::size_t still_held = 0;
    for (const jage::ecs::Entity e : held) still_held += renderer.is_entity_held(world.id(), e.id()) ? 1 : 0;
    std::printf("    held after the destroy: %zu of %zu, global held %zu (before %zu)\n", still_held, held.size(), rn::Renderer::global_held_entities(), held_before);
    JAGE_CHECK(still_held == 0 && !renderer.is_group_held(kGroup) && rn::Renderer::global_held_entities() == held_before);
}

namespace {
bool against_shared_texture_draw_reference(std::string_view scene_name, jage::rhi::Backend backend, const std::vector<std::uint8_t>& pixels) {
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/texture-draw-" + std::string(scene_name) + ".rgba";
    std::vector<std::uint8_t> ref;
    if (pixels.empty()) return false;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(file, pixels, ref, backend == jage::rhi::Backend::Metal);
    if (!loaded) return loaded.outcome == jage::test::ReferenceOutcome::Written;
    if (ref.size() != pixels.size()) { jage::test::keep_actual(file, pixels); return false; }
    if (backend == jage::rhi::Backend::Metal) {
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 1);
        if (diff != 0) { std::printf("    texture-draw-%s: %zu bytes beyond 1 level on Metal\n", std::string(scene_name).c_str(), diff); jage::test::keep_actual(file, pixels); }
        return diff == 0;
    }
    const std::size_t total = pixels.size() / 4;
    std::size_t over = 0;
    for (std::size_t i = 0; i < total; ++i) {
        int worst = 0;
        for (std::size_t c = 0; c < 4; ++c) worst = std::max(worst, std::abs(static_cast<int>(pixels[i * 4 + c]) - static_cast<int>(ref[i * 4 + c])));
        if (worst > 4) ++over;
    }
    const bool ok = over * 200 <= total;
    if (!ok) { std::printf("    texture-draw-%s: %zu of %zu pixels beyond 4 levels\n", std::string(scene_name).c_str(), over, total); jage::test::keep_actual(file, pixels); }
    return ok;
}
}  // namespace

JAGE_TEST(runtime, brush_distance_and_contact_match_the_deepest_circle_of_the_stroke) {
    namespace r = jage::rhi;
    auto dev = jage::test::try_create_native_device("brush-distance", true);
    if (!jage::test::require_graphics_device(dev, "brush distance")) return;
    if (!dev->capabilities().compute || !dev->capabilities().compute_buffers) return jage::test::skip("brush distance needs writable buffers");
    const auto file = JAGE_RENDERER_FIXTURES "/shaders/brush_distance.slang";
    auto request = rn::shader_request(*dev, file, "csBrushDistance", r::ShaderStage::Compute, {}, {}, std::source_location::current());
    request.search_paths.emplace_back(JAGE_RENDERER_FIXTURES "/shaders");
    rn::Renderer::Shader shader;
    shader.result = jage::shaders::compile(request);
    std::string error;
    if (!rn::create_shader_object(*dev, file, request.entry, r::ShaderStage::Compute, shader, error)) {
        std::printf("    brush distance: %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }

    struct Stroke { float ax, ay, bx, by, r0, r1; };
    constexpr Stroke strokes[] = {{-4, 0, 4, 0, 1, 5}, {3, 4, -3, -4, 7, 1}, {0, 4, 0, -4, 2, 2},
                                  {-2, -1, 2, 2, 0, 4.875f}, {1, 1, 1, 1, 3, 3}, {1, -2, 1, -2, 0, 2},
                                  {0, 0, 1, 2, 5, 1}, {-1, 0, 1, 0, 1, 3}};
    using Sample = std::array<float, 8>;
    std::vector<Sample> samples;
    for (const auto& s : strokes) {
        for (int y = -8; y < 8; ++y) for (int x = -16; x < 16; ++x)
            samples.push_back({s.ax, s.ay, s.bx, s.by, 0.5f * static_cast<float>(x), static_cast<float>(y), s.r0, s.r1});
    }
    samples.front() = {0, 0, 0.00005f, 0, 1, 0, 1, 1};  // below the minimum stroke length a tie takes the start
    const auto size = samples.size() * sizeof(Sample);
    const auto pipe = dev->create_compute_pipeline({shader.object.get(), "brush-distance"});
    const auto data = dev->create_buffer({size, r::BufferUsage::Storage | r::BufferUsage::CopySource, r::MemoryKind::Device, "brush-samples"},
                                         {reinterpret_cast<const std::uint8_t*>(samples.data()), size});
    const auto back = dev->create_buffer({size, r::BufferUsage::CopyDest, r::MemoryKind::Readback, "brush-results"});
    JAGE_CHECK(pipe.valid() && data.valid() && back.valid());
    if (!pipe.valid() || !data.valid() || !back.valid()) return;
    auto* list = dev->create_command_list(r::QueueType::Graphics, "brush-distance");
    list->begin();
    const r::BufferBarrier write[] = {{data, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    list->barrier({}, write);
    r::ComputePassDesc pass;
    pass.name = "brush-distance";
    list->begin_compute_pass(pass);
    list->set_pipeline(pipe);
    list->set_parameter_buffer(r::BindingKind::StorageBuffer, shader.slot("gSamples"), data, 0);
    list->dispatch(static_cast<std::uint32_t>(samples.size() / 64), 1, 1);
    list->end_compute_pass();
    const r::BufferBarrier read[] = {{data, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    list->barrier({}, read);
    list->copy_buffer(data, 0, back, 0, size);
    list->end();
    r::CommandList* lists[] = {list};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    std::vector<Sample> results(samples.size());
    const void* mapped = dev->map(back);
    JAGE_CHECK(mapped != nullptr);
    if (mapped != nullptr) {
        std::memcpy(results.data(), mapped, size);
        dev->unmap(back);
    }
    dev->destroy_command_list(list);
    dev->destroy(back);
    dev->destroy(data);
    dev->destroy(pipe);

    const auto widen = [](const Sample& sample) {
        std::array<double, 8> values{};
        for (std::size_t k = 0; k < sample.size(); ++k) values[k] = static_cast<double>(sample[k]);
        return values;
    };
    std::array<double, 5> worst{};
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto [ax, ay, bx, by, x, y, r0, r1] = widen(samples[i]);
        auto circle = [&](double t) {
            const double dx = x - (ax + (bx - ax) * t), dy = y - (ay + (by - ay) * t);
            const double radius = r0 + (r1 - r0) * t;
            return std::array<double, 5>{std::sqrt(dx * dx + dy * dy) - radius, radius, t, dx, dy};
        };
        // Sample the whole stroke, then the intervals on either side of the winning sample.
        auto best = circle(r1 > r0 ? 1.0 : 0.0);
        double first = 0.0, step = 1.0 / 256;
        const bool short_stroke = std::hypot(bx - ax, by - ay) <= 1e-4;
        for (int pass_index = 0; pass_index < 3 && !short_stroke; ++pass_index) {
            for (int j = 0; j <= 256; ++j) {
                const double t = first + j * step;
                if (t < 0 || t > 1) continue;
                const auto candidate = circle(t);
                if (candidate[0] < best[0]) best = candidate;
            }
            first = best[2] - step;
            step /= 128;
        }
        const auto got = widen(results[i]);
        const double actual[] = {got[0], got[1], got[2], got[4], got[5]};
        for (std::size_t k = 0; k < worst.size(); ++k) {
            const double diff = std::abs(actual[k] - best[k]);
            worst[k] = std::isfinite(diff) ? std::max(worst[k], diff) : std::numeric_limits<double>::infinity();
        }
    }
    std::printf("    brush: %zu points, max errors sd=%g radius=%g t=%g dx=%g dy=%g\n", samples.size(), worst[0], worst[1], worst[2], worst[3], worst[4]);
    JAGE_CHECK(worst[0] < 1e-5 && worst[1] < 1e-5 && worst[2] < 2e-6 && worst[3] < 1e-5 && worst[4] < 1e-5);
}

namespace {
void texture_draw_scenes_on(jage::rhi::Device& dev) {
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    for (const std::string_view name : {"brush", "max", "min", "mask", "stamp", "clip"}) {
        std::vector<std::uint8_t> first, second;
        JAGE_CHECK(rn::render_texture_draw_scene(renderer, name, 256, 256, first, error));
        JAGE_CHECK(rn::render_texture_draw_scene(renderer, name, 256, 256, second, error));
        JAGE_CHECK(!first.empty() && first == second);
        JAGE_CHECK(against_shared_texture_draw_reference(name, dev.capabilities().backend, first));
    }
    JAGE_CHECK(dev.gpu_errors() == 0u);
}
}  // namespace

JAGE_TEST(runtime, texture_draw_scenes_match_references_on_every_backend_and_are_deterministic) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-texture-draw", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    texture_draw_scenes_on(*dev);
    dev.reset();
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl30, jage::rhi::DeviceClass::Gl31}) {
        std::unique_ptr<jage::rhi::Device> gl = jage::test::create_gles_device(cls, "the texture draws");
        if (gl == nullptr) break;
        texture_draw_scenes_on(*gl);
    }
    jage::jobs::stop();
}

// Staged draws land before the renderer's own gated calls: a blit reads the staged clear, a destroy draws it first.
JAGE_TEST(runtime, staged_texture_draws_land_before_a_blit_and_a_destroy) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-staged-texture-draws", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t source = renderer.create_render_texture("staged-source", 4, 4);
    const std::uint64_t dest = renderer.create_render_texture("staged-dest", 4, 4);
    const std::uint64_t doomed = renderer.create_render_texture("staged-doomed", 4, 4);
    JAGE_CHECK(source != 0 && dest != 0 && doomed != 0);
    const rn::TextureDrawOp blue = rn::TextureDrawOp::make_clear({0.0f, 0.0f, 1.0f, 1.0f});
    JAGE_CHECK(renderer.stage_texture_draw(source, std::span<const rn::TextureDrawOp>(&blue, 1)));
    const std::size_t staged = renderer.staged_texture_draws();
    JAGE_CHECK(renderer.blit(source, dest));
    const std::size_t after_blit = renderer.staged_texture_draws();
    jage::assets::Image read;
    JAGE_CHECK(renderer.read_render_texture(dest, read) && read.width == 4 && read.pixels.size() >= 16);
    const float* px = reinterpret_cast<const float*>(read.pixels.data());
    JAGE_CHECK(renderer.stage_texture_draw(doomed, std::span<const rn::TextureDrawOp>(&blue, 1)));
    std::uint64_t refused = 0;
    {
        const jage::core::ThreadErrorScope errors;
        JAGE_CHECK(renderer.destroy_texture(doomed));
        refused = errors.errors();
    }
    std::printf("    staged %zu, after the blit %zu, blit read %.2f %.2f %.2f %.2f, after the destroy %zu (errors %llu)\n", staged, after_blit, static_cast<double>(px[0]), static_cast<double>(px[1]),
                static_cast<double>(px[2]), static_cast<double>(px[3]), renderer.staged_texture_draws(), static_cast<unsigned long long>(refused));
    JAGE_CHECK(staged == 1 && after_blit == 0);
    JAGE_CHECK(near(px[0], 0.0f, 0.01f) && near(px[1], 0.0f, 0.01f) && near(px[2], 1.0f, 0.01f) && near(px[3], 1.0f, 0.01f));
    JAGE_CHECK(renderer.staged_texture_draws() == 0 && refused == 0);
    (void)renderer.destroy_texture(source);
    (void)renderer.destroy_texture(dest);
    jage::jobs::stop();
}

JAGE_TEST(runtime, texture_draw_promotion_readback_blends_property_block_and_refusals) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-texture-draw-ops", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));

    // Promotion preserves existing SetPixels + Apply content and read_drawn_texture unpremultiplies back to straight sRGB.
    const std::uint64_t tex = renderer.create_texture("promo-test", 32, 32, rn::TextureFormat::RGBA8, false, true);
    JAGE_CHECK(tex != 0);
    std::vector<sc::Color> red(32u * 32u, sc::Color{1.0f, 0.0f, 0.0f, 1.0f});
    JAGE_CHECK(renderer.runtime_texture(tex)->set_pixels(red) && renderer.apply_texture(tex));
    const std::uint64_t ver_before = renderer.runtime_texture(tex)->version();
    JAGE_CHECK(!renderer.is_drawn_runtime_texture(tex));
    JAGE_CHECK(renderer.draw_brush(tex, rn::TextureDrawOp::make_brush({16, 16}, {16, 16}, 6.0f, 6.0f, 1.0f, 1.0f, {0.0f, 0.0f, 1.0f, 1.0f}, 1.0f, rn::TextureBlendMode::Alpha)));
    JAGE_CHECK(renderer.is_drawn_runtime_texture(tex) && renderer.drawable_texture_handle(tex).valid());
    JAGE_CHECK(renderer.read_drawn_texture(tex));
    JAGE_CHECK(renderer.runtime_texture(tex)->version() > ver_before);
    const sc::Color corner = renderer.runtime_texture(tex)->get_pixel(2, 2);
    const sc::Color center = renderer.runtime_texture(tex)->get_pixel(16, 16);
    JAGE_CHECK(corner.r > 0.95f && corner.b < 0.05f && center.b > 0.95f && center.r < 0.05f);

    // Semi-transparent linear stroke on transparent black unpremultiplies without double-premultiplication.
    const std::uint64_t lin = renderer.create_texture("unpremul-test", 16, 16, rn::TextureFormat::RGBAFloat, true, false);
    JAGE_CHECK(lin != 0);
    JAGE_CHECK(renderer.clear_texture(lin, {0.0f, 0.0f, 0.0f, 0.0f}));
    JAGE_CHECK(renderer.draw_brush(lin, rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.8f, 0.2f, 0.1f, 0.5f}, 1.0f, rn::TextureBlendMode::Alpha)));
    JAGE_CHECK(renderer.read_drawn_texture(lin));
    const sc::Color semi = renderer.runtime_texture(lin)->get_pixel(8, 8);
    JAGE_CHECK(near(semi.r, 0.8f, 0.02f) && near(semi.g, 0.2f, 0.02f) && near(semi.b, 0.1f, 0.02f) && near(semi.a, 0.5f, 0.02f));

    // Replace transparent clear inside a clip rect zeroes inside and preserves outside.
    const rn::TextureClipRect clip{4, 4, 8, 8};
    JAGE_CHECK(renderer.clear_texture(lin, {0.0f, 0.0f, 0.0f, 0.0f}, 0, rn::TextureMaskChannel::Alpha, &clip, rn::TextureBlendMode::Replace));
    JAGE_CHECK(renderer.read_drawn_texture(lin));
    const sc::Color cleared_in = renderer.runtime_texture(lin)->get_pixel(8, 8);
    const sc::Color kept_out = renderer.runtime_texture(lin)->get_pixel(3, 8);
    JAGE_CHECK(near(cleared_in.a, 0.0f, 1e-4f) && near(cleared_in.r, 0.0f, 1e-4f));
    JAGE_CHECK(kept_out.a > 0.4f && kept_out.r > 0.6f);

    // Additive clamps target alpha <= 1.0 across overlapping strokes; Max does not accumulate on self-overlap.
    const std::uint64_t rt = renderer.create_render_texture("blend-rt", 16, 16);
    JAGE_CHECK(rt != 0 && renderer.release_render_texture(rt));
    const rn::TextureDrawOp add_ops[] = {
        rn::TextureDrawOp::make_clear({0.0f, 0.0f, 0.0f, 0.0f}),
        rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.4f, 0.1f, 0.0f, 0.8f}, 1.0f, rn::TextureBlendMode::Additive),
        rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.4f, 0.1f, 0.0f, 0.8f}, 1.0f, rn::TextureBlendMode::Additive),
    };
    JAGE_CHECK(renderer.draw_texture(rt, add_ops));
    jage::assets::Image rt_img;
    JAGE_CHECK(renderer.read_render_texture(rt, rt_img) && rt_img.pixels.size() >= 16u * 16u * 16u);
    if (rt_img.pixels.size() >= 16u * 16u * 16u) {
        const auto* rt_f = reinterpret_cast<const float*>(rt_img.pixels.data());
        const float* add_px = rt_f + (8u * 16u + 8u) * 4u;
        JAGE_CHECK(add_px[0] > 0.6f && add_px[3] <= 1.001f && add_px[3] > 0.9f);
    }

    const rn::TextureDrawOp max_ops[] = {
        rn::TextureDrawOp::make_clear({0.0f, 0.0f, 0.0f, 0.0f}),
        rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.5f, 0.2f, 0.0f, 0.6f}, 1.0f, rn::TextureBlendMode::Max),
        rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.5f, 0.8f, 0.0f, 0.5f}, 1.0f, rn::TextureBlendMode::Max),
    };
    JAGE_CHECK(renderer.draw_texture(rt, max_ops));
    JAGE_CHECK(renderer.read_render_texture(rt, rt_img) && rt_img.pixels.size() >= 16u * 16u * 16u);
    if (rt_img.pixels.size() >= 16u * 16u * 16u) {
        const auto* rt_f = reinterpret_cast<const float*>(rt_img.pixels.data());
        const float* max_px = rt_f + (8u * 16u + 8u) * 4u;
        JAGE_CHECK(near(max_px[0], 0.30f, 0.01f) && near(max_px[1], 0.40f, 0.01f) && near(max_px[3], 0.60f, 0.01f));
    }

    // Multiply preserves dst.a and darkens painted pixels.
    JAGE_CHECK(renderer.draw_brush(rt, rn::TextureDrawOp::make_brush({8, 8}, {8, 8}, 6.0f, 6.0f, 1.0f, 1.0f, {0.5f, 0.5f, 0.5f, 1.0f}, 1.0f, rn::TextureBlendMode::Multiply)));
    JAGE_CHECK(renderer.read_render_texture(rt, rt_img) && rt_img.pixels.size() >= 16u * 16u * 16u);
    if (rt_img.pixels.size() >= 16u * 16u * 16u) {
        const auto* rt_f = reinterpret_cast<const float*>(rt_img.pixels.data());
        const float* mul_px = rt_f + (8u * 16u + 8u) * 4u;
        JAGE_CHECK(near(mul_px[0], 0.15f, 0.01f) && near(mul_px[1], 0.20f, 0.01f) && near(mul_px[3], 0.60f, 0.01f));
    }

    // Blit from promoted RuntimeTexture copies premultiplied without double-premultiplication.
    JAGE_CHECK(renderer.clear_texture(lin, {0.8f, 0.4f, 0.2f, 0.5f}));
    JAGE_CHECK(renderer.blit(lin, rt));
    JAGE_CHECK(renderer.read_render_texture(rt, rt_img) && rt_img.pixels.size() >= 16u * 16u * 16u);
    if (rt_img.pixels.size() >= 16u * 16u * 16u) {
        const auto* rt_f = reinterpret_cast<const float*>(rt_img.pixels.data());
        JAGE_CHECK(near(rt_f[0], 0.4f, 0.01f) && near(rt_f[1], 0.2f, 0.01f) && near(rt_f[3], 0.5f, 0.01f));
    }

    // PropertyBlock overriding _BaseMap with a promoted RuntimeTexture sets kFeatureBaseMapPremultiplied.
    rn::PropertyBlock pb;
    pb.set_texture("_BaseMap", rn::Renderer::texture_reference(tex));
    rn::GpuMaterial rec{};
    std::vector<std::string> unknown;
    pb.apply(rec, renderer.textures(), unknown);
    JAGE_CHECK(unknown.empty() && (rec.features & rn::GpuMaterial::kFeatureBaseMapPremultiplied) != 0);

    // Uneven capsule taper and stroke edge cases (0 points no-op, 1 point dab).
    const rn::TextureStrokePoint one_pt[] = {{{8, 8}, 4.0f, 1.0f}};
    JAGE_CHECK(renderer.draw_stroke(rt, {}, {1, 1, 1, 1}));
    JAGE_CHECK(renderer.draw_stroke(rt, one_pt, {1, 0, 0, 1}));
    JAGE_CHECK(renderer.draw_brush(rt, rn::TextureDrawOp::make_brush({8, 8}, {9, 8}, 6.0f, 0.0f, 1.0f, 0.0f, {0, 1, 0, 1}, 1.0f, rn::TextureBlendMode::Alpha)));

    // Atomic refusals leave destination untouched and emit Error diagnostics.
    {
        jage::core::ThreadErrorScope err_scope;
        JAGE_CHECK(!renderer.draw_brush(0, rn::TextureDrawOp::make_brush({4, 4}, {4, 4}, 2.0f, 2.0f, 1.0f, 1.0f, {1, 1, 1, 1})));
        JAGE_CHECK(!renderer.draw_stamp(tex, rn::TextureDrawOp::make_stamp(tex, {8, 8}, {8, 8})));
        JAGE_CHECK(!renderer.draw_brush(tex, rn::TextureDrawOp::make_brush({4, 4}, {4, 4}, -1.0f, 2.0f, 1.0f, 1.0f, {1, 1, 1, 1})));
        JAGE_CHECK(!renderer.draw_brush(tex, rn::TextureDrawOp::make_brush({std::numeric_limits<float>::quiet_NaN(), 4}, {4, 4}, 2.0f, 2.0f, 1.0f, 1.0f, {1, 1, 1, 1})));
        JAGE_CHECK(!renderer.draw_stamp(tex, rn::TextureDrawOp::make_stamp(lin, {8, 8}, {0, 8})));
        JAGE_CHECK(err_scope.errors() >= 5);
    }

    JAGE_CHECK(renderer.destroy_texture(rt));
    JAGE_CHECK(renderer.destroy_texture(lin));
    JAGE_CHECK(renderer.destroy_texture(tex));
    jage::jobs::stop();
}

namespace {
// Metal's file within one level on Metal; D3D12, Vulkan and the GL device within four levels at one pixel in 200.
bool against_material_draw_reference(std::string_view scene_name, jage::rhi::Backend backend, const std::vector<std::uint8_t>& pixels) {
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/material-draw-" + std::string(scene_name) + ".rgba";
    std::vector<std::uint8_t> ref;
    if (pixels.empty()) return false;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(file, pixels, ref, backend == jage::rhi::Backend::Metal);
    if (!loaded) return loaded.outcome == jage::test::ReferenceOutcome::Written;
    if (ref.size() != pixels.size()) { jage::test::keep_actual(file, pixels); return false; }
    std::size_t over = 0, worst_all = 0;
    for (std::size_t i = 0; i < pixels.size() / 4; ++i) {
        int worst = 0;
        for (std::size_t c = 0; c < 4; ++c) worst = std::max(worst, std::abs(static_cast<int>(pixels[i * 4 + c]) - static_cast<int>(ref[i * 4 + c])));
        worst_all = std::max<std::size_t>(worst_all, static_cast<std::size_t>(worst));
        if (worst > (backend == jage::rhi::Backend::Metal ? 1 : 4)) ++over;
    }
    const bool ok = backend == jage::rhi::Backend::Metal ? over == 0 : over * 200 <= pixels.size() / 4;
    std::printf("    material-draw-%s on %.*s: %zu pixels over the bound, largest difference %zu\n", std::string(scene_name).c_str(), static_cast<int>(jage::rhi::backend_name(backend).size()), jage::rhi::backend_name(backend).data(), over, worst_all);
    if (!ok) jage::test::keep_actual(file, pixels);
    return ok;
}

void material_draw_scenes_on(jage::rhi::Device& dev) {
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    for (const std::string_view name : {"blit", "graph", "procedural", "ping-pong", "mesh"}) {
        std::vector<std::uint8_t> first, second;
        jage::core::ThreadErrorScope errors;
        const bool drawn = rn::render_material_draw_scene(renderer, name, first, error) && rn::render_material_draw_scene(renderer, name, second, error);
        if (!drawn) std::printf("    %.*s: %s\n", static_cast<int>(name.size()), name.data(), error.c_str());
        JAGE_CHECK(drawn && !first.empty() && first == second && errors.errors() == 0);
        JAGE_CHECK(against_material_draw_reference(name, dev.capabilities().backend, first));
    }
    JAGE_CHECK(dev.gpu_errors() == 0u);
}
}  // namespace

JAGE_TEST(runtime, material_draw_scenes_match_references_on_every_backend) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-material-draw", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    material_draw_scenes_on(*dev);
    dev.reset();
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl30, jage::rhi::DeviceClass::Gl31}) {
        std::unique_ptr<jage::rhi::Device> gl = jage::test::create_gles_device(cls, "the material draws");
        if (gl == nullptr) break;
        material_draw_scenes_on(*gl);
    }
    jage::jobs::stop();
}

JAGE_TEST(runtime, material_blit_copies_the_source_upright_and_refuses_hazards) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-material-blit", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    // a white Unlit material copies its main texture: pixel (x, y) of the target is pixel (x, y) of the source
    const std::uint64_t src = renderer.create_texture("blit-src", 8, 8, rn::TextureFormat::RGBAFloat, true, false);
    for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 8; ++x) renderer.runtime_texture(src)->set_pixel(x, y, {(static_cast<float>(x) + 0.5f) / 8.0f, (static_cast<float>(y) + 0.5f) / 8.0f, 0.25f, 1.0f});
    JAGE_CHECK(renderer.apply_texture(src));
    const std::uint64_t rt = renderer.create_render_texture("blit-rt", 8, 8);
    const std::uint64_t rt2 = renderer.create_render_texture("blit-rt2", 8, 8);
    const std::uint64_t white = renderer.create_material("blit-white", rn::RuntimeMaterial("Unlit"));
    JAGE_CHECK(src != 0 && rt != 0 && rt2 != 0 && white != 0);
    JAGE_CHECK(renderer.blit(src, rt, white, 0));
    jage::assets::Image img;
    JAGE_CHECK(renderer.read_render_texture(rt, img) && img.pixels.size() == 8u * 8u * 16u);
    if (img.pixels.size() == 8u * 8u * 16u) {
        const auto* f = reinterpret_cast<const float*>(img.pixels.data());
        float worst = 0.0f;
        for (std::uint32_t y = 0; y < 8; ++y)
            for (std::uint32_t x = 0; x < 8; ++x) {
                const float* p = f + (y * 8 + x) * 4;
                worst = std::max({worst, std::fabs(p[0] - (static_cast<float>(x) + 0.5f) / 8.0f), std::fabs(p[1] - (static_cast<float>(y) + 0.5f) / 8.0f), std::fabs(p[2] - 0.25f), std::fabs(p[3] - 1.0f)});
            }
        std::printf("    the copy's largest difference from the source: %g\n", static_cast<double>(worst));
        JAGE_CHECK(worst < 0.002f);
    }
    // ping-pong between two render textures keeps working; one into itself is refused
    JAGE_CHECK(renderer.blit(rt, rt2, white, 0) && renderer.blit(rt2, rt, white, -1));
    const std::uint64_t draws = renderer.material_draws();
    {
        jage::core::ThreadErrorScope errors;
        JAGE_CHECK(!renderer.blit(rt, rt, white, 0));
        JAGE_CHECK(!renderer.blit(src, rt, white, 1));
        JAGE_CHECK(!renderer.blit(src, rt, 0x7777777777ull, 0));
        JAGE_CHECK(!renderer.blit(src, 0x7777777778ull, white, 0));
        rn::RuntimeMaterial reads_target("Unlit");
        JAGE_CHECK(reads_target.set_texture("_BaseMap", rn::Renderer::texture_reference(rt)));
        const std::uint64_t hazard = renderer.create_material("blit-hazard", reads_target);
        JAGE_CHECK(!renderer.blit(0, rt, hazard, 0));
        rn::MeshIntoParams params;
        params.mesh = 0x7777777779ull;
        params.material = white;
        JAGE_CHECK(!renderer.draw_mesh_into(rt, params));
        std::printf("    refusals: %zu errors\n", static_cast<std::size_t>(errors.errors()));
        JAGE_CHECK(errors.errors() == 6);
    }
    JAGE_CHECK(renderer.material_draws() == draws);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    jage::jobs::stop();
}

namespace {
// The rhi errors emitted on any thread while it lives: a draw a device refuses is one.
struct RhiErrorCount {
    std::atomic<std::uint64_t> count{0};
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    RhiErrorCount() { prev = jage::core::diagnostic_sink(&prev_user); jage::core::replace_diagnostic_sink(&sink, this); }
    ~RhiErrorCount() { jage::core::replace_diagnostic_sink(prev, prev_user); }
    RhiErrorCount(const RhiErrorCount&) = delete;
    RhiErrorCount& operator=(const RhiErrorCount&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* u) {
        auto* self = static_cast<RhiErrorCount*>(u);
        if (d.severity >= jage::core::Severity::Error && d.subsystem == "rhi") self->count.fetch_add(1, std::memory_order_relaxed);
        if (self->prev != nullptr) self->prev(d, self->prev_user);
    }
};
}  // namespace

// A render texture bound as a shader global is still a material draw's destination; only a material whose graph reads that global is refused.
JAGE_TEST(runtime, a_render_texture_bound_as_a_shader_global_takes_a_material_blit_and_refuses_its_reader) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-material-blit", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        const std::uint64_t src = renderer.create_texture("global-blit-src", 8, 8, rn::TextureFormat::RGBAFloat, true, false);
        for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 8; ++x) renderer.runtime_texture(src)->set_pixel(x, y, {(static_cast<float>(x) + 0.5f) / 8.0f, (static_cast<float>(y) + 0.5f) / 8.0f, 0.25f, 1.0f});
        JAGE_CHECK(renderer.apply_texture(src));
        const std::uint64_t rt = renderer.create_render_texture("global-blit-rt", 8, 8), rt2 = renderer.create_render_texture("global-blit-rt2", 8, 8);
        const std::uint64_t white = renderer.create_material("global-blit-white", rn::RuntimeMaterial("Unlit"));
        JAGE_CHECK(src != 0 && rt != 0 && rt2 != 0 && white != 0);
        // an Unlit graph whose colour is the global texture _BlitMask
        constexpr std::uint64_t kReader = 7101;
        {
            namespace sg = jage::shadergraph;
            sg::Graph g = sg::new_graph("global-reader", sg::TargetMaterial::Unlit);
            std::string pt, nt, ns, gerr, base_block;
            JAGE_CHECK(sg::add_property(g, "texture2d", "Mask", "_BlitMask", pt, gerr));
            JAGE_CHECK(sg::set_property(g, pt, "declaration", jage::core::json::Value("global"), gerr));
            jage::core::json::Object of;
            of.emplace_back("property", jage::core::json::Value(pt));
            JAGE_CHECK(sg::add_node(g, "Property", 0, 0, jage::core::json::Value(std::move(of)), nt, gerr));
            JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ns, gerr));
            JAGE_CHECK(sg::connect(g, nt, 0, ns, 1, gerr));
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
            JAGE_CHECK(!base_block.empty() && sg::connect(g, ns, 0, base_block, 0, gerr));
            std::vector<std::string> issues;
            const std::uint32_t gm = rn::add_graph_material(renderer.materials(), renderer.textures(), "test/global-reader", g, "global-reader", jage::core::json::Value(jage::core::json::Object{}), {}, {}, issues);
            const std::span<const std::string> read = renderer.materials().material_global_names(gm);
            JAGE_CHECK(issues.empty() && read.size() == 1 && read[0] == "_BlitMask");
            renderer.bind_material(kReader, gm);
        }
        renderer.set_global_texture("_BlitMask", renderer.textures().find(rn::Renderer::texture_reference(rt)), 8, 8);
        // the largest difference of a render texture from the source's ramp
        auto worst_of = [&](std::uint64_t id) {
            jage::assets::Image img;
            float worst = 9.0f;
            if (renderer.read_render_texture(id, img) && img.pixels.size() == 8u * 8u * 16u) {
                const auto* f = reinterpret_cast<const float*>(img.pixels.data());
                worst = 0.0f;
                for (std::uint32_t y = 0; y < 8; ++y)
                    for (std::uint32_t x = 0; x < 8; ++x) {
                        const float* px = f + (y * 8 + x) * 4;
                        worst = std::max({worst, std::fabs(px[0] - (static_cast<float>(x) + 0.5f) / 8.0f), std::fabs(px[1] - (static_cast<float>(y) + 0.5f) / 8.0f), std::fabs(px[2] - 0.25f), std::fabs(px[3] - 1.0f)});
                    }
            }
            return worst;
        };
        const RhiErrorCount refused;
        // 1. a material that does not read the global draws into its texture
        JAGE_CHECK(renderer.blit(src, rt, white, 0));
        const float held = worst_of(rt);
        // 2. the reader draws the global's texture into another one
        JAGE_CHECK(renderer.blit(0, rt2, kReader, 0));
        const float read = worst_of(rt2);
        std::printf("    the global's texture differs from its blit's source by %g, the reader's copy of it by %g; %llu rhi errors\n", static_cast<double>(held), static_cast<double>(read),
                    static_cast<unsigned long long>(refused.count.load()));
        JAGE_CHECK(held < 0.002f && read < 0.01f && refused.count.load() == 0);
        // 3. the reader into the global's own texture is refused before any draw
        const std::uint64_t draws = renderer.material_draws();
        {
            jage::core::ThreadErrorScope errors;
            JAGE_CHECK(!renderer.blit(src, rt, kReader, 0));
            std::printf("    the reader into its global's texture: %s\n", std::string(errors.first_error()).c_str());
            JAGE_CHECK(errors.errors() == 1 && errors.first_error().find("samples the destination texture") != std::string_view::npos);
        }
        JAGE_CHECK(renderer.material_draws() == draws && worst_of(rt) < 0.002f);
        JAGE_CHECK(dev->gpu_errors() == 0u);
    }
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_dynamic_mesh_drawn_into_a_render_texture_covers_its_half) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "material mesh draws")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t mesh = renderer.create_mesh("material-draw-tri");
    rn::DynamicMesh& m = *renderer.dynamic_mesh(mesh);
    const sc::Vec3 positions[] = {{-1, -1, 0.5f}, {1, -1, 0.5f}, {-1, 1, 0.5f}};
    const sc::Vec2 uvs[] = {{0, 1}, {1, 1}, {0, 0}};
    const std::uint32_t indices[] = {0, 1, 2, 0, 2, 1};
    JAGE_CHECK(m.set_positions(positions) && m.set_uvs(0, uvs) && m.set_indices(indices));
    rn::RuntimeMaterial fill("Unlit");
    JAGE_CHECK(fill.set_color("_BaseColor", {0.2f, 0.6f, 0.9f, 1.0f}));
    const std::uint64_t mat = renderer.create_material("material-draw-tri-fill", fill);
    const std::uint64_t rt = renderer.create_render_texture("material-draw-tri-rt", 8, 8);
    rn::MeshIntoParams p;
    p.mesh = mesh;
    p.material = mat;
    p.clear = true;
    dev->begin_frame();
    JAGE_CHECK(renderer.blit(0, rt, mat, 0));
    JAGE_CHECK(renderer.draw_mesh_into(rt, p));
    dev->end_frame();
    jage::assets::Image img;
    JAGE_CHECK(renderer.read_render_texture(rt, img));
    const float* f = reinterpret_cast<const float*>(img.pixels.data());
    const float* bottom_left = f + (6 * 8 + 1) * 4;
    const float* top_right = f + (1 * 8 + 6) * 4;
    std::printf("    bottom-left %.3f %.3f, top-right alpha %.3f\n", static_cast<double>(bottom_left[1]), static_cast<double>(bottom_left[3]), static_cast<double>(top_right[3]));
    JAGE_CHECK(std::fabs(bottom_left[1] - 0.6f) < 0.01f && std::fabs(bottom_left[3] - 1.0f) < 0.01f && top_right[3] < 0.01f);
    jage::jobs::stop();
}

// Bindless texture 0 is white with alpha 1, a gather's hit at the far plane: a lit draw into a texture must not read it at that depth.
JAGE_TEST(runtime, a_lit_mesh_drawn_into_a_texture_keeps_its_light_at_the_far_plane) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "material mesh draws")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t mesh = renderer.create_mesh("material-draw-far");
    rn::DynamicMesh& m = *renderer.dynamic_mesh(mesh);
    const sc::Vec3 positions[] = {{-1, -1, 0}, {3, -1, 0}, {-1, 3, 0}}, normals[] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const sc::Vec2 uvs[] = {{0, 1}, {2, 1}, {0, -1}};
    const std::uint32_t indices[] = {0, 1, 2, 0, 2, 1};
    JAGE_CHECK(m.set_positions(positions) && m.set_normals(normals) && m.set_uvs(0, uvs) && m.set_indices(indices));
    const std::uint64_t mat = renderer.create_material("material-draw-far-lit", rn::RuntimeMaterial("Lit"));
    const std::uint64_t rt = renderer.create_render_texture("material-draw-far-rt", 1, 1);  // one pixel: the one texel the white texture has
    const auto drawn_at = [&](float depth) {
        rn::MeshIntoParams p;
        p.mesh = mesh;
        p.material = mat;
        p.clear = true;
        p.world = rn::Mat4::translation(0, 0, -depth);
        p.view_projection = rn::Mat4::orthographic(1, 1, 0.3f, 2000);
        jage::assets::Image img;
        dev->begin_frame();
        const bool ok = renderer.draw_mesh_into(rt, p);
        dev->end_frame();
        std::array<float, 4> px{-1, -1, -1, -1};
        JAGE_CHECK(ok && renderer.read_render_texture(rt, img) && img.pixels.size() == sizeof px);
        if (img.pixels.size() == sizeof px) std::memcpy(px.data(), img.pixels.data(), sizeof px);
        return px;
    };
    const std::array<float, 4> at_100 = drawn_at(100), at_1000 = drawn_at(1000);  // the draw's far plane lies at 1000
    std::printf("    lit at 100 m %.4f %.4f %.4f, at 1000 m %.4f %.4f %.4f\n", static_cast<double>(at_100[0]), static_cast<double>(at_100[1]), static_cast<double>(at_100[2]), static_cast<double>(at_1000[0]),
                static_cast<double>(at_1000[1]), static_cast<double>(at_1000[2]));
    JAGE_CHECK(at_100[3] > 0.99f && at_1000[3] > 0.99f);
    for (std::size_t c = 0; c < 3; ++c) JAGE_CHECK(std::fabs(at_100[c] - at_1000[c]) < 0.002f);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    jage::jobs::stop();
}

namespace {
// A SolidColor screen camera with nothing in its layers: the frames go to clear_only_frame (manual 15, "A camera with nothing to draw").
void clear_camera(jage::ecs::World& world) {
    const jage::ecs::Entity cam = spawn(world, {0, 0, 5}, {0, 0, 0, 1}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->main = true;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {0.1f, 0.2f, 0.3f, 1};
}
bool clear_only(ReleaseRenderer& r) {
    jage::schema::Color colour{};
    r.world.advance_tick();
    return r.renderer->clear_only_frame(r.world, r.settings, colour);
}
}  // namespace

// A streamed far-field set arriving while the frames are clear-only ends them, and so does the state of its sources unloading.
JAGE_TEST(runtime, a_streamed_far_field_set_arriving_during_clear_only_frames_draws) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    clear_camera(r.world);
    JAGE_CHECK(clear_only(r));
    jage::assets::HlodProxy proxy;
    proxy.cell_size = 64;
    proxy.members = 1;
    proxy.layers = 1;
    proxy.vertices.resize(3);
    const float corners[3][3] = {{-1, -1, -4}, {1, -1, -4}, {0, 1, -4}};
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) proxy.vertices[static_cast<std::size_t>(i)].position[k] = corners[i][k];
    for (auto& v : proxy.vertices) { v.normal[1] = 0; v.normal[2] = 1; }
    proxy.indices = {0, 1, 2};
    proxy.bounds_min[0] = proxy.bounds_min[1] = -1; proxy.bounds_min[2] = -4;
    proxy.bounds_max[0] = proxy.bounds_max[1] = 1; proxy.bounds_max[2] = -4;
    std::string error;
    JAGE_CHECK(r.renderer->add_streamed_hlod_set("clear-only/far", rn::Renderer::prepare_hlod_proxies(std::span<const jage::assets::HlodProxy>(&proxy, 1)), error));
    const bool clear_with_set = clear_only(r);
    JAGE_CHECK(!clear_with_set && r.frame());
    std::printf("    a set added: clear-only %d, streamed sets shown %u\n", clear_with_set ? 1 : 0, r.renderer->stats().hlod_streamed_shown);
    JAGE_CHECK(r.renderer->stats().hlod_streamed_shown == 1);
    r.renderer->set_streamed_hlod_sources("clear-only/far", true);
    JAGE_CHECK(!clear_only(r) && r.frame() && r.renderer->stats().hlod_streamed_shown == 0 && clear_only(r));
    r.renderer->set_streamed_hlod_sources("clear-only/far", false);
    const bool clear_sources_gone = clear_only(r);
    JAGE_CHECK(!clear_sources_gone && r.frame() && r.renderer->stats().hlod_streamed_shown == 1);
}

// An IsVisualReady ask during clear-only frames reaches the streamer, and the asset reads as ready once it is bound.
JAGE_TEST(runtime, an_is_visual_ready_ask_during_clear_only_frames_reaches_the_streamer) {
    AwaitRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    clear_camera(r.world);
    constexpr std::uint64_t kMesh = 0x5e1ea5e000002675ull, kMaterial = 0x5e1ea5e000002676ull;
    const std::uint64_t materials[] = {kMaterial};
    JAGE_CHECK(!r.renderer->assets_visual_ready(kMesh, materials));
    JAGE_CHECK(clear_only(r) && clear_only(r));
    std::printf("    wanted after two clear-only frames: %zu ids\n", r.wanted.size());
    JAGE_CHECK(r.wanted.size() == 2 && std::count(r.wanted.begin(), r.wanted.end(), kMesh) == 1 && std::count(r.wanted.begin(), r.wanted.end(), kMaterial) == 1);
    r.bind_test_mesh(kMesh);
    r.scene_material(kMaterial, "await/clear-only-material", "await/clear-only-texture");
    r.renderer->finish_awaited_asset(kMesh, true);
    r.renderer->finish_awaited_asset(kMaterial, true);
    JAGE_CHECK(clear_only(r) && r.renderer->assets_visual_ready(kMesh, materials) && r.renderer->await_counts().pending == 0);
}

// A release during clear-only frames frees at the next of them; the frames stay clear-only.
JAGE_TEST(runtime, a_release_during_clear_only_frames_frees_at_the_next_of_them) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    clear_camera(r.world);
    constexpr std::uint64_t kMaterial = 0x5e1ea5e000002677ull;
    r.scene_material(kMaterial, "release/clear-only-material", "release/clear-only-texture");
    JAGE_CHECK(clear_only(r) && r.renderer->bound_material(kMaterial) != 0xFFFFFFFFu);
    r.release_all();
    JAGE_CHECK(clear_only(r));
    const rn::Renderer::AssetCounts after = r.renderer->asset_counts();
    std::printf("    after the release: %llu materials and %llu textures freed\n", static_cast<unsigned long long>(after.freed_materials), static_cast<unsigned long long>(after.freed_textures));
    JAGE_CHECK(r.renderer->bound_material(kMaterial) == 0xFFFFFFFFu && after.freed_materials == 1 && after.freed_textures == 1);
}

// An asset a drawn frame missed is asked of the binder at the next frame start, a clear-only one as well.
JAGE_TEST(runtime, an_asset_a_drawn_frame_missed_binds_again_at_a_clear_only_frame) {
    ReleaseRenderer r;
    if (!jage::test::require_graphics_device(r.renderer, "runtime renderer")) return;
    clear_camera(r.world);
    constexpr std::uint64_t kMesh = 0x5e1ea5e000002678ull;
    const auto bind_mesh = [&] {
        r.renderer->bind_mesh(kMesh, r.renderer->meshes().add_primitive("rebind/clear-only-cube", rn::make_cube(2)));
        r.renderer->own_asset(kMesh, rn::Renderer::AssetOwner::Scenes, {"rebind/clear-only-cube"});
    };
    bind_mesh();
    std::vector<std::uint64_t> asked;
    r.renderer->set_asset_binder([&](std::uint64_t id, rn::Renderer::MissedAsset) {
        asked.push_back(id);
        bind_mesh();
        return true;
    });
    const jage::ecs::Entity cube = spawn(r.world, {0, 0, -4}, {0, 0, 0, 1}, jage::ecs::type_id<rn::MeshRenderer>());
    r.world.get<rn::MeshRenderer>(cube)->mesh.id = kMesh;
    JAGE_CHECK(!clear_only(r));
    // the release frees the mesh at the next frame start, whose extract misses it
    r.release_all();
    JAGE_CHECK(r.frame() && r.renderer->bound_mesh(kMesh) == 0 && asked.empty());
    r.world.set_enabled(cube, false);
    JAGE_CHECK(clear_only(r));
    std::printf("    binder asks after the clear-only frame: %zu, mesh bound %d\n", asked.size(), r.renderer->bound_mesh(kMesh) != 0 ? 1 : 0);
    JAGE_CHECK(asked.size() == 1 && asked[0] == kMesh && r.renderer->bound_mesh(kMesh) != 0);
}

// Async RuntimeTexture readback records a non-blocking GPU copy for whole or rect, survives later redraws, and keeps gpu_waits == 0.
JAGE_TEST(runtime, async_texture_readback_whole_rect_redraw_and_refusals_without_gpu_wait) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-async-texture-readback", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    const jage::jobs::ScopedStart pool;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));

    const std::uint64_t tex = renderer.create_texture("async-rb-srgb", 32, 24, rn::TextureFormat::RGBA8, false, false);
    const std::uint64_t ref = renderer.create_texture("async-rb-ref", 32, 24, rn::TextureFormat::RGBA8, false, false);
    const std::uint64_t cpu_only = renderer.create_texture("async-rb-cpu", 16, 16, rn::TextureFormat::RGBA8, false, false);
    const std::uint64_t doomed = renderer.create_texture("async-rb-doomed", 16, 16, rn::TextureFormat::RGBA8, false, false);
    JAGE_CHECK(tex != 0 && ref != 0 && cpu_only != 0 && doomed != 0);

    // Non-promoted CPU runtime texture completes at once with zero GPU waits.
    std::vector<sc::Color> cpu_px(16u * 16u, sc::Color{0.25f, 0.5f, 0.75f, 1.0f});
    JAGE_CHECK(renderer.runtime_texture(cpu_only)->set_pixels(cpu_px));
    dev->begin_frame();
    const std::uint64_t cpu_req = renderer.request_texture_readback(cpu_only, 4, 4, 6, 5);
    std::uint32_t cw = 0, ch = 0;
    std::vector<std::uint8_t> cbytes;
    JAGE_CHECK(cpu_req != 0 && renderer.poll_texture_readback(cpu_req, cw, ch, cbytes) == 1);
    JAGE_CHECK(cw == 6 && ch == 5 && cbytes.size() == 6u * 5u * 4u);
    JAGE_CHECK(cbytes[0] == 64 && cbytes[1] == 128 && cbytes[2] == 191 && cbytes[3] == 255);
    JAGE_CHECK(dev->frame_stats().gpu_waits == 0);
    dev->end_frame();

    // Paint identical initial content into tex and ref (clear + blue brush) and compute exact sync control on ref outside play frames.
    const rn::TextureDrawOp ops[2] = {
        rn::TextureDrawOp::make_clear({0.8f, 0.2f, 0.1f, 0.5f}),
        rn::TextureDrawOp::make_brush({20.0f, 12.0f}, {20.0f, 12.0f}, 5.0f, 5.0f, 1.0f, 1.0f, {0.1f, 0.3f, 0.9f, 1.0f}, 1.0f, rn::TextureBlendMode::Alpha),
    };
    JAGE_CHECK(renderer.draw_texture(ref, ops));
    JAGE_CHECK(renderer.read_drawn_texture(ref));
    const jage::assets::Image expected = renderer.runtime_texture(ref)->rgba8();
    JAGE_CHECK(expected.width == 32 && expected.height == 24 && expected.pixels.size() == 32u * 24u * 4u);

    // Refusals: unknown target, out-of-bounds rect, zero dimension, empty rect with non-zero origin.
    {
        const jage::core::ThreadErrorScope errors;
        JAGE_CHECK(renderer.request_texture_readback(0) == 0);
        JAGE_CHECK(renderer.request_texture_readback(0xdeadbeefull) == 0);
        JAGE_CHECK(renderer.request_texture_readback(tex, 1, 0, 0, 0) == 0);
        JAGE_CHECK(renderer.request_texture_readback(tex, 0, 0, 10, 0) == 0);
        JAGE_CHECK(renderer.request_texture_readback(tex, 25, 0, 10, 4) == 0);
        JAGE_CHECK(renderer.request_texture_readback(tex, 0, 20, 4, 10) == 0);
        JAGE_CHECK(errors.errors() >= 5);
    }

    // Request whole + rect async readback on promoted tex inside an open frame, then overwrite tex with green immediately.
    dev->begin_frame();
    JAGE_CHECK(renderer.draw_texture(tex, ops));
    JAGE_CHECK(renderer.is_drawn_runtime_texture(tex));
    const std::uint64_t whole_req = renderer.request_texture_readback(tex);
    const std::uint64_t rect_req = renderer.request_texture_readback(tex, 16, 8, 10, 8);
    JAGE_CHECK(whole_req != 0 && rect_req != 0);
    JAGE_CHECK(renderer.clear_texture(tex, {0.0f, 1.0f, 0.0f, 1.0f}));
    JAGE_CHECK(renderer.clear_texture(doomed, {0.5f, 0.5f, 0.0f, 1.0f}));
    const std::uint64_t doomed_req = renderer.request_texture_readback(doomed);
    JAGE_CHECK(doomed_req != 0 && renderer.destroy_texture(doomed));
    std::uint64_t total_gpu_waits = dev->frame_stats().gpu_waits;
    dev->end_frame();

    std::uint32_t ww = 0, wh = 0, rw = 0, rh = 0, dw = 0, dh = 0;
    std::vector<std::uint8_t> wbytes, rbytes, dbytes;
    std::int32_t wst = 0, rst = 0, dst = 0;
    const jage::test::HangDeadline deadline(10.0);
    int polls = 0;
    while ((wst == 0 || rst == 0 || dst == 0) && deadline.open()) {
        dev->begin_frame();
        if (wst == 0) wst = renderer.poll_texture_readback(whole_req, ww, wh, wbytes);
        if (rst == 0) rst = renderer.poll_texture_readback(rect_req, rw, rh, rbytes);
        if (dst == 0) dst = renderer.poll_texture_readback(doomed_req, dw, dh, dbytes);
        total_gpu_waits += dev->frame_stats().gpu_waits;
        dev->end_frame();
        ++polls;
        if (wst == 0 || rst == 0 || dst == 0) jage::platform::sleep_ns(1'000'000);
    }
    std::printf("    async readback polls=%d gpu_waits=%llu whole=%d (%ux%u) rect=%d (%ux%u) doomed=%d (%ux%u)\n",
                polls, static_cast<unsigned long long>(total_gpu_waits), wst, ww, wh, rst, rw, rh, dst, dw, dh);
    JAGE_CHECK(total_gpu_waits == 0);
    JAGE_CHECK(wst == 1 && ww == 32 && wh == 24 && wbytes == expected.pixels);
    JAGE_CHECK(rst == 1 && rw == 10 && rh == 8 && rbytes.size() == 10u * 8u * 4u);
    if (rbytes.size() == 10u * 8u * 4u) {
        bool rect_exact = true;
        for (std::uint32_t yy = 0; yy < 8; ++yy) {
            const std::size_t exp_off = (static_cast<std::size_t>(8 + yy) * 32u + 16u) * 4u;
            const std::size_t got_off = static_cast<std::size_t>(yy) * 10u * 4u;
            if (std::memcmp(rbytes.data() + got_off, expected.pixels.data() + exp_off, 10u * 4u) != 0) rect_exact = false;
        }
        JAGE_CHECK(rect_exact);
    }
    JAGE_CHECK(dst == 1 && dw == 16 && dh == 16 && dbytes.size() == 16u * 16u * 4u);
    // Polling a consumed or unknown id returns -1.
    JAGE_CHECK(renderer.poll_texture_readback(whole_req, ww, wh, wbytes) == -1);

    // Pending read-back cap refuses excess requests cleanly and recovers once drained.
    std::vector<std::uint64_t> capped;
    capped.reserve(rn::Renderer::kMaxPendingTextureReadbacks);
    for (std::size_t i = 0; i < rn::Renderer::kMaxPendingTextureReadbacks; ++i) {
        const std::uint64_t id = renderer.request_texture_readback(cpu_only, 0, 0, 4, 4);
        JAGE_CHECK(id != 0);
        capped.push_back(id);
    }
    JAGE_CHECK(renderer.request_texture_readback(cpu_only, 0, 0, 4, 4) == 0);
    for (const std::uint64_t id : capped) JAGE_CHECK(renderer.poll_texture_readback(id, cw, ch, cbytes) == 1);

    // Request ids are unique across renderer instances (no cross-renderer id collision on swap).
    {
        rn::Renderer second(*dev);
        const std::uint64_t t2 = second.create_texture("async-rb-r2", 8, 8, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(t2 != 0);
        const std::uint64_t r2_id = second.request_texture_readback(t2, 0, 0, 4, 4);
        JAGE_CHECK(r2_id != 0 && r2_id != whole_req && r2_id != rect_req && r2_id != cpu_req);
        JAGE_CHECK(second.poll_texture_readback(r2_id, cw, ch, cbytes) == 1);
        (void)second.destroy_texture(t2);
    }

#if defined(__APPLE__)
    // A prior refused submission while idle (e.g. app backgrounded on iOS) must not fail a later healthy read-back.
    if (dev->capabilities().backend == jage::rhi::Backend::Metal) {
        const std::uint64_t refused_before = dev->refused_submits();
        jage::rhi::metal_faults::refuse_submits(1);
        (void)dev->submit(jage::rhi::QueueType::Graphics, {});
        jage::rhi::metal_faults::refuse_submits(0);
        JAGE_CHECK(dev->refused_submits() > refused_before);
        dev->begin_frame();
        JAGE_CHECK(renderer.draw_texture(tex, ops));
        const std::uint64_t after_bg = renderer.request_texture_readback(tex);
        dev->end_frame();
        JAGE_CHECK(after_bg != 0);
        std::int32_t bg_st = 0;
        std::uint32_t bg_w = 0, bg_h = 0;
        std::vector<std::uint8_t> bg_bytes;
        const jage::test::HangDeadline bg_deadline(10.0);
        while (bg_st == 0 && bg_deadline.open()) {
            dev->begin_frame();
            bg_st = renderer.poll_texture_readback(after_bg, bg_w, bg_h, bg_bytes);
            dev->end_frame();
            if (bg_st == 0) jage::platform::sleep_ns(1'000'000);
        }
        std::printf("    after prior refused submit: state=%d (%ux%u) exact=%d\n",
                    bg_st, bg_w, bg_h, (bg_bytes == expected.pixels) ? 1 : 0);
        JAGE_CHECK(bg_st == 1 && bg_w == 32 && bg_h == 24 && bg_bytes == expected.pixels);
    }
#endif

    (void)renderer.destroy_texture(tex);
    (void)renderer.destroy_texture(ref);
    (void)renderer.destroy_texture(cpu_only);
}

// Two renderers on one device share one asset material entry: a rebind of unchanged content leaves the other renderer's record
// alone, changed content (a value, a graph material value, a sub-graph file) reaches it.
JAGE_TEST(runtime, a_rebind_reaches_another_renderer_only_when_the_material_changed) {
    namespace sg = jage::shadergraph;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "shared asset materials")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer a(*dev), b(*dev);
    std::string error;
    JAGE_CHECK(a.init(error) && b.init(error));
    const rn::MaterialTextureLoader load = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;

    // a library material
    constexpr std::uint64_t kLib = 0x2972000000000001ull;
    rn::MaterialAsset lib;
    lib.surface.smoothness = 0.25f;
    auto bind_lib = [&](rn::Renderer& r, const rn::MaterialAsset& asset) {
        r.bind_material(kLib, rn::add_material_asset(r.materials(), r.textures(), "shared/lib", asset, load, issues));
        r.bind_material_asset(kLib, "shared/lib", asset);
    };

    // a graph material whose graph uses a sub-graph file
    jage::test::TempDir dir("shared-asset-materials");
    const std::string assets_dir = dir.child("assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    sg::Graph sub;
    sub.name = "Pick";
    sub.kind = sg::GraphKind::SubGraph;
    std::string id;
    jage::core::json::Array outs;
    jage::core::json::Value out(jage::core::json::Object{});
    out.set("id", jage::core::json::Value(1));
    out.set("name", jage::core::json::Value("Out"));
    out.set("type", jage::core::json::Value("float"));
    outs.push_back(out);
    jage::core::json::Value out_settings(jage::core::json::Object{});
    out_settings.set("outputs", jage::core::json::Value(std::move(outs)));
    JAGE_CHECK(sg::add_node(sub, "SubGraphOutput", 0, 0, out_settings, id, error));
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "graphs/pick.shadersubgraph"), sub, error));
    sg::Graph graph = sg::new_graph("Shared", sg::TargetMaterial::Lit);
    std::string prop;
    JAGE_CHECK(sg::add_property(graph, "float", "Gloss", "_Gloss", prop, error));
    jage::core::json::Value node_settings(jage::core::json::Object{});
    node_settings.set("subgraph", jage::core::json::Value("pick.shadersubgraph"));
    JAGE_CHECK(sg::add_node(graph, "SubGraph", 0, 0, node_settings, id, error));
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "graphs/shared.shadergraph"), graph, error));
    constexpr std::uint64_t kGraph = 0x2972000000000002ull;
    const jage::core::json::Value material = sg::default_material(graph, "graphs/shared.shadergraph", "shared");
    auto bind_graph = [&](rn::Renderer& r, const jage::core::json::Value& m) {
        auto source = std::make_shared<rn::GraphMaterialSource>();
        source->assets_dir = assets_dir;
        JAGE_CHECK(sg::load_graph(p::join(assets_dir, "graphs/shared.shadergraph"), source->graph, error));
        rn::GraphMaterialLayout layout;
        const std::uint32_t index = rn::load_graph_material(r.materials(), r.textures(), "shared/graph", m, assets_dir, load, issues, {}, &layout);
        r.bind_material(kGraph, index);
        r.bind_graph_material_asset(kGraph, source, m, "shared/graph", index, layout);
    };

    bind_lib(a, lib);
    bind_graph(a, material);
    a.sync_runtime_assets();
    std::uint64_t records = a.runtime_material_records();

    // the same content bound into the other renderer: nothing for the first to record
    bind_lib(b, lib);
    bind_graph(b, material);
    a.sync_runtime_assets();
    JAGE_CHECK(a.runtime_material_records() == records);
    records = a.runtime_material_records();

    // a changed value reaches the first renderer's record
    rn::MaterialAsset changed = lib;
    changed.surface.smoothness = 0.75f;
    bind_lib(b, changed);
    a.sync_runtime_assets();
    JAGE_CHECK(a.runtime_material_records() == records + 1);
    records = a.runtime_material_records();
    const rn::GpuMaterial* rec = a.materials().record(a.bound_material(kLib));
    JAGE_CHECK(rec != nullptr && rec->smoothness == 0.75f);

    // a changed graph material value reaches it
    jage::core::json::Value glossy = material;
    jage::core::json::Value props = glossy.find("properties") != nullptr ? *glossy.find("properties") : jage::core::json::Value(jage::core::json::Object{});
    props.set("_Gloss", jage::core::json::Value(0.5));
    glossy.set("properties", std::move(props));
    bind_graph(b, glossy);
    a.sync_runtime_assets();
    JAGE_CHECK(a.runtime_material_records() == records + 1);
    records = a.runtime_material_records();
    float gloss = 0;
    const auto read = a.read_asset_material(kGraph);
    JAGE_CHECK(read.value != nullptr && read.value->get_float("_Gloss", gloss) && gloss == 0.5f);

    // a changed sub-graph file with the same graph and material reaches it too
    sub.name = "Pick again";
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "graphs/pick.shadersubgraph"), sub, error));
    bind_graph(b, glossy);
    a.sync_runtime_assets();
    JAGE_CHECK(a.runtime_material_records() == records + 1);
    records = a.runtime_material_records();
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    jage::jobs::stop();
}

JAGE_TEST(runtime, a_morph_only_user_does_not_prevent_a_later_skin_bind) {
    auto dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "shape and skin binding")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::MaterialOverrideScene ms;
    JAGE_CHECK(rn::build_material_override_scene(renderer, world, ms, error));
    const auto actor = ms.cubes.back();
    const auto mesh = world.get_read<rn::MeshRenderer>(actor)->mesh.id;
    jage::assets::MeshBlob blob;
    auto& p = blob.lods.emplace_back().mesh;
    p = rn::make_cube(0.8f);
    p.joints.resize(p.positions.size() * 4);
    p.weights.resize(p.positions.size() * 4);
    for (std::size_t i = 0; i < p.positions.size(); ++i) p.weights[4 * i] = 1;
    auto& frame = p.shapes.emplace_back();
    frame.name = "Smile";
    frame.deltas.push_back({0, {0, 0.1f, 0}, {}, {}});
    JAGE_CHECK(renderer.bind_skin(mesh, blob, {}));
    std::vector<std::uint8_t> pixels;
    const auto settings = rn::test_scene_settings();
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    JAGE_CHECK(!renderer.has_skin(mesh));
    JAGE_CHECK(world.add(actor, jage::ecs::type_id<rn::SkinnedMesh>()));
    const jage::assets::Mat4 bind[1] = {};
    if (!renderer.has_skin(mesh)) JAGE_CHECK(renderer.bind_skin(mesh, blob, bind));
    renderer.set_pose_source([actor](const auto&, auto e, auto, std::span<rn::Mat4> bones) {
        JAGE_CHECK(e.id() == actor.id() && bones.size() == 1);
        if (bones.empty()) return false;
        bones.front() = rn::Mat4::translation(0.3f, 0, 0);
        return true;
    });
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    const auto stats = renderer.skin_stats();
    std::printf("    joints %u, dispatches %u\n", stats.joints, stats.dispatches);
    JAGE_CHECK(stats.joints == 1 && stats.dispatches == 1);
}

JAGE_TEST(runtime, a_three_frame_shape_plays_the_same_after_glb_export) {
    namespace asset = jage::assets;
    asset::Model source;
    auto& prim = source.meshes.emplace_back().primitives.emplace_back();
    prim.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    prim.indices = {0, 1, 2};
    prim.shapes = {{"Arc", 0.25f, 0, {{0, {0.01f, 0.02f, 0}, {}, {}}}},
                   {"Arc", 0.5f, 0, {{0, {0.03f, 0.03f, 0}, {}, {}}}},
                   {"Arc", 1, 0, {{0, {0.06f, 0, 0}, {}, {}}}}};
    source.nodes.emplace_back().mesh = 0;
    source.roots.push_back(0);
    asset::Model back;
    std::string error;
    JAGE_CHECK(asset::load_gltf(asset::save_glb(source), "", back, error));
    if (back.meshes.empty() || back.meshes.front().primitives.empty()) return;
    const auto at = [](const asset::MeshPrimitive& mesh, float weight) {
        const std::size_t ends[] = {mesh.shapes.size()};
        const float weights[] = {weight};
        asset::Vec3 p = mesh.positions.front();
        rn::each_shape_frame(ends, weights, [&](std::size_t i) { return mesh.shapes[i].threshold; }, [&](std::size_t i, float factor) {
            for (const auto& d : mesh.shapes[i].deltas) if (d.vertex == 0) {
                p.x += d.position.x * factor;
                p.y += d.position.y * factor;
            }
        });
        return p;
    };
    const auto& loaded = back.meshes.front().primitives.front();
    JAGE_CHECK(loaded.shapes.size() == 3);
    if (loaded.shapes.empty()) return;
    for (const float w : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
        const auto a = at(prim, w), b = at(loaded, w);
        std::printf("    Arc %.2f at %.6f %.6f m\n", static_cast<double>(w), static_cast<double>(b.x), static_cast<double>(b.y));
        JAGE_CHECK(std::hypot(a.x - b.x, a.y - b.y) <= 1e-5f);
    }
}

JAGE_TEST(runtime, in_between_palette_interpolates_and_extends_the_last_segment) {
    const rn::ShapeFrameRow frames[] = {{0.5f, 1, 12, 1}, {1, 2, 22, 1}, {1, 3, 32, 1}};
    const std::size_t ends[] = {2, 3};
    auto rows = [&](float weight) {
        const float weights[] = {weight, 0};
        std::vector<float> palette(12);
        float extent = 0;
        JAGE_CHECK(rn::append_shape_palette(frames, ends, weights, palette, extent) == 4);
        return palette;
    };
    const auto half = rows(0.5f), middle = rows(0.75f), over = rows(1.25f);
    JAGE_CHECK(half.size() == 24 && half[12] == 1 && half[16] == 12 && half[18] == 1);
    JAGE_CHECK(middle.size() == 24 && middle[12] == 2 && middle[16] == 12 && middle[20] == 22 && middle[18] == 0.5f && middle[22] == 0.5f);
    JAGE_CHECK(over.size() == 24 && over[12] == 2 && over[18] == -0.5f && over[22] == 1.5f);
}

namespace {
void bench_heads(std::size_t count, std::size_t active) {
    auto dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "shape benchmark")) return;
    const jage::jobs::ScopedStart pool;
    rn::Renderer renderer(*dev);
    std::string error;
    jage::ecs::World world;
    rn::SkinScene scene;
    if (!renderer.init(error) || !rn::build_skin_scene(renderer, world, rn::SkinSceneKind::Head, scene, error)) { JAGE_CHECK(false); return; }
    const auto mesh = world.get_read<rn::MeshRenderer>(jage::ecs::Entity::from_id(scene.head))->mesh.id;
    const std::string dir = JAGE_RENDERER_FIXTURES "/skin/LeePerrySmith";
    std::vector<std::uint8_t> bytes;
    jage::assets::Model model;
    if (!jage::platform::read_file(dir + "/LeePerrySmith.glb", bytes) || !jage::assets::load_gltf(bytes, dir, model, error)
        || model.meshes.empty() || model.meshes.front().primitives.empty()) { JAGE_CHECK(false); return; }
    jage::assets::MeshBlob blob;
    auto& head = blob.lods.emplace_back().mesh;
    head = std::move(model.meshes.front().primitives.front());
    std::vector<std::size_t> face;
    for (std::size_t i = 0; i < head.positions.size(); ++i) if (head.positions[i].z > 0) face.push_back(i);
    if (face.size() < 72) { JAGE_CHECK(false); return; }
    std::size_t deltas = 0;
    for (std::size_t i = 0; i < 72; ++i) {
        auto& frame = head.shapes.emplace_back();
        frame.name = "Expression" + std::to_string(i);
        const auto center = head.positions[face[i * face.size() / 72]];
        for (std::size_t v = 0; v < head.positions.size(); ++v) {
            const auto point = head.positions[v];
            const float x = point.x - center.x, y = point.y - center.y, z = point.z - center.z;
            const float falloff = 1 - (x * x + y * y + z * z) / (0.65f * 0.65f);
            if (falloff > 0) frame.deltas.push_back({static_cast<std::uint32_t>(v), {0, 0.01f * falloff, 0}, {}, {}});
        }
        deltas += frame.deltas.size();
    }
    JAGE_CHECK(renderer.bind_skin(mesh, blob, {}));
    int calls = 0;
    renderer.set_shape_source([&](const auto&, auto, auto names, std::span<float> weights) {
        ++calls;
        JAGE_CHECK(weights.size() == 72 && names.size() == weights.size());
        for (std::size_t k = 0; k < active; ++k) weights[k * weights.size() / active] = 0.5f;
    });
    const auto first = jage::ecs::Entity::from_id(scene.head);
    const auto place = *world.get_read<jage::scene::Transform>(first);
    const auto draw = *world.get_read<rn::MeshRenderer>(first);
    for (std::size_t k = 1; k < count; ++k) {
        const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        auto& at = *world.get<jage::scene::Transform>(e);
        at = place;
        at.position.x += 0.5f * static_cast<float>(k % 10);
        at.position.z -= 0.5f * static_cast<float>(k / 10);
        *world.get<rn::MeshRenderer>(e) = draw;
    }
    renderer.time_skinning(true);
    auto settings = rn::test_scene_settings();
    settings.frustum_culling = false;
    std::vector<std::uint8_t> pixels;
    for (int i = 0; i < 4; ++i) JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    const auto warm = renderer.skin_stats();
    calls = 0;
    std::vector<double> cpu;
    for (int i = 0; i < 32; ++i) {
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        cpu.push_back(static_cast<double>(renderer.skin_stats().cpu_ns) / 1000);
    }
    std::ranges::sort(cpu);
    const auto stats = renderer.skin_stats();
    JAGE_CHECK(calls == static_cast<int>(32 * count) && stats.dispatches == count && stats.vertices == count * head.positions.size());
    const auto frames = stats.timed_frames - warm.timed_frames;
    if (frames && stats.timed_vertices > warm.timed_vertices) {
        const double ns = static_cast<double>(stats.timed_gpu_ns - warm.timed_gpu_ns);
        std::printf("    %zu heads, %zu of 72 channels active, %zu deltas a head, %u vertices, %llu samples, %.1f GPU us/frame, %.1f GPU ns/1000 vertices, %.1f CPU us/frame (median)\n",
            count, active, deltas, stats.vertices, static_cast<unsigned long long>(frames), ns / 1000 / static_cast<double>(frames),
            ns * 1000 / static_cast<double>(stats.timed_vertices - warm.timed_vertices), cpu[cpu.size() / 2]);
    }
}
}  // namespace

JAGE_TEST(bench, a_full_head_with_72_active_shape_channels) { bench_heads(1, 72); }

JAGE_TEST(bench, one_twenty_and_a_hundred_talking_heads) { for (const std::size_t count : {1u, 20u, 100u}) bench_heads(count, 12); }
JAGE_TEST(runtime, render_secondary_camera_draws_into_target_and_preserves_primary_stats) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("secondary-cam-test", true);
    if (!jage::test::require_graphics_device(dev, "render_secondary_camera")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));

    jage::ecs::World world;
    rn::CameraTargetScene cs;
    JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    const rn::RenderStats before_stats = renderer.stats();

    jage::rhi::TextureDesc td{};
    td.width = 32;
    td.height = 32;
    td.format = renderer.scene_color_format();
    td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled;
    td.name = "secondary-cam-test";
    const jage::rhi::TextureHandle sec_tex = dev->create_texture(td);
    JAGE_CHECK(sec_tex.valid());
    jage::rhi::ResourceState sec_state = jage::rhi::ResourceState::Common;

    rn::ExtractedCamera sec{};
    sec.valid = true;
    sec.entity = 42;
    sec.camera.clear_flags = rn::CameraClearFlags::SolidColor;
    sec.camera.clear_color = {0.9f, 0.1f, 0.1f, 1.0f};
    sec.camera.post_processing = false;
    rn::RenderSettings sec_settings = settings;
    sec_settings.width = 32;
    sec_settings.height = 32;

    dev->begin_frame();
    JAGE_CHECK(renderer.render_secondary_camera(world, sec, sec_tex, sec_state, 32, 32, sec_settings));
    const rn::RenderStats after_stats = renderer.stats();
    JAGE_CHECK(after_stats.cameras == before_stats.cameras);
    JAGE_CHECK(after_stats.draws == before_stats.draws);
    JAGE_CHECK(after_stats.triangles == before_stats.triangles);
    JAGE_CHECK(sec_state != jage::rhi::ResourceState::Common);
    dev->end_frame();
    dev->wait_idle();
    dev->destroy(sec_tex);
}

JAGE_TEST(runtime, a_secondary_camera_sees_the_same_far_from_the_world_origin) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("secondary-cam-far", true);
    if (!jage::test::require_graphics_device(dev, "render_secondary_camera")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    // the scene with everything in it moved by `x`: the preview's camera moves along, so its picture stays
    const auto picture = [&](float x, float& origin) {
        rn::Renderer renderer(*dev);
        jage::ecs::World world;
        rn::CameraTargetScene cs;
        std::string error;
        JAGE_CHECK(renderer.init(error) && rn::build_camera_target_scene(renderer, world, cs, error));
        for (const jage::ecs::Entity e : {cs.main_camera, cs.target_camera, cs.cube, cs.screen, cs.sun}) world.get<jage::scene::Transform>(e)->position.x += x;
        world.advance_tick();
        const rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> frame, bytes;
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        origin = renderer.render_origin().x;
        rn::ExtractedCamera sec{};
        sec.valid = true;
        sec.entity = 42;
        sec.camera = *world.get<rn::Camera>(cs.target_camera);
        sec.camera.target_texture = {};
        sec.world = jage::scene::Mat4::translation(x, 0.8f, 2.6f);
        rn::RenderSettings small = settings;
        small.width = small.height = 64;
        jage::rhi::TextureDesc td{};
        td.width = td.height = 64;
        JAGE_CHECK(renderer.scene_color_format() == jage::rhi::Format::RGBA16Float);
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::CopySource;
        td.name = "secondary-far";
        const jage::rhi::TextureHandle target = dev->create_texture(td);
        jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
        dev->begin_frame();
        JAGE_CHECK(renderer.render_secondary_camera(world, sec, target, state, 64, 64, small));
        dev->end_frame();
        JAGE_CHECK(texture_bytes(*dev, target, 64, 64, 8, bytes));
        dev->destroy(target);
        std::vector<float> out(bytes.size() / 2);
        for (std::size_t i = 0; i < out.size(); ++i) { std::uint16_t half = 0; std::memcpy(&half, &bytes[i * 2], 2); out[i] = half_to_float(half); }
        return out;
    };
    float near_origin = 0, far_origin = 0;
    const auto here = picture(0, near_origin), there = picture(1100, far_origin);
    JAGE_CHECK(near_origin == 0 && far_origin == 1024 && here.size() == there.size() && !here.empty());
    std::size_t differ = 0;
    for (std::size_t i = 0; i < std::min(here.size(), there.size()); ++i) differ += std::fabs(here[i] - there[i]) > 8.0f / 255.0f ? 1 : 0;
    std::printf("    %zu of %zu values differ 1100 m out\n", differ, here.size());
    JAGE_CHECK(differ < here.size() / 50);
}

JAGE_TEST(runtime, four_millimetres_of_depth_survive_a_moving_close_near_plane) {
    namespace r = jage::rhi;
    using jage::scene::Transform;
    auto dev = jage::test::try_create_native_device("poster-depth", true);
    if (!jage::test::require_graphics_device(dev, "poster depth")) return;
    if (dev->capabilities().backend == jage::rhi::Backend::Gles) {
        std::printf("poster depth requires zero-to-one clip space\n");
        return;
    }
    if (!jage::jobs::started()) jage::jobs::start();
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    jage::ecs::World world;
    const auto box = [&](std::uint64_t id, const char* name, jage::assets::Vec3 size, bool red) {
        const jage::ecs::TypeId types[]{jage::ecs::type_id<Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const auto e = world.create(types);
        auto* mesh = world.get<rn::MeshRenderer>(e);
        mesh->mesh.id = id;
        mesh->material.id = id + 10;
        rn::GpuMaterial mat;
        mat.flags = rn::kUnlit;
        mat.base_color[0] = red ? 1.0f : 0.3f;
        mat.base_color[1] = mat.base_color[2] = red ? 0.0f : 0.3f;
        renderer.bind_mesh(id, renderer.meshes().add_primitive(name, jage::assets::scaled_primitive(rn::make_cube(1), size, {})));
        renderer.bind_material(id + 10, renderer.materials().add(name, mat, "Unlit", false, false));
        return e;
    };
    const auto board = box(101, "depth/board", {3, 2, 0.1f}, false);
    const auto poster = box(102, "depth/poster", {2.8f, 1.8f, 0.004f}, true);
    const jage::ecs::TypeId ct[]{jage::ecs::type_id<Transform>(), jage::ecs::type_id<rn::Camera>()};
    const auto camera = world.create(ct);
    const sc::Quat yaw{0, 0.10626814f, 0, 0.9943375f};
    world.get<Transform>(camera)->rotation = yaw;
    rn::Camera lens;
    lens.fov = 6;
    lens.far_plane = 1000;
    lens.clear_flags = rn::CameraClearFlags::SolidColor;
    rn::RenderSettings settings;
    settings.width = 160;
    settings.height = 90;
    settings.post = settings.shadows = false;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.reflection_probe_blending = true;
    r::TextureDesc td;
    td.width = settings.width;
    td.height = settings.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "poster-second-camera";
    const auto target = dev->create_texture(td);
    JAGE_CHECK(target.valid());
    if (!target.valid()) return;
    r::ResourceState state = r::ResourceState::Common;
    rn::ExtractedCamera second{};
    second.valid = true;
    second.entity = 42;
    const sc::Vec2 places[]{{0, 0}, {1387, -604}, {1300, 1700}, {2400, -700}, {4000, 0}, {12000, 0}, {0, 20000}};
    const auto four = r::supported_samples(dev->capabilities(), 4);
    for (unsigned mode = 0; mode < 3; ++mode) {
        lens.msaa = settings.msaa = mode == 2 ? four : 1u;
        settings.depth_normals_prepass = mode != 0;
        const bool capture = mode == 2;
        jage::ecs::Entity probe{};
        if (capture) {
            const jage::ecs::TypeId pt[]{jage::ecs::type_id<Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
            probe = world.create(pt);
            auto& pr = *world.get<rn::ReflectionProbe>(probe);
            pr.type = rn::ReflectionProbeType::Realtime;
            pr.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
            pr.resolution = 128;
            pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor;
        }
        for (const float near_distance : {0.02f, 0.04f, 0.2f}) {
            lens.near_plane = near_distance;
            *world.get<rn::Camera>(camera) = lens;
            if (capture) world.get<rn::ReflectionProbe>(probe)->near_clip = near_distance;
            std::array<std::vector<std::uint8_t>, 21> originals, previews;
            std::array<std::vector<std::uint32_t>, 21> interior;
            std::array<std::array<std::array<float, 3>, 3>, 21> probe_reference{};
            for (const auto place : places) {
                world.get<Transform>(board)->position = {place.x, 1.5f, place.y};
                world.get<Transform>(poster)->position = {place.x, 1.5f, place.y + 0.052f};
                for (std::size_t step = 0; step < originals.size(); step += near_distance < 0.1f ? 1u : 5u) {
                    const float x = 8.0f + static_cast<float>(step) * 0.001f;
                    const auto local = rn::Mat4::trs({x, 2, 37}, yaw, {1, 1, 1});
                    auto& reference = originals[step];
                    auto& preview = previews[step];
                    const sc::Vec3 eye{place.x + x, 2, place.y + 37};
                    world.get<Transform>(camera)->position = eye;
                    if (capture) world.get<Transform>(probe)->position = eye;
                    world.advance_tick();
                    std::vector<std::uint8_t> image, bytes;
                    JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
                    JAGE_CHECK(renderer.stats().depth_normals == settings.depth_normals_prepass);
                    if (capture) {
                        rn::ReflectionProbeReadback result;
                        const bool ok = renderer.stats().probe_faces == 6 && renderer.read_reflection_probe(probe.id(), result) && result.has_content;
                        JAGE_CHECK(ok);
                        if (ok) {
                            for (std::size_t sample = 0; sample < probe_reference[step].size(); ++sample) {
                                const float dx = static_cast<float>(sample) * 0.5f - 0.5f;
                                const auto rgb = rn::test::chain_texel(result, dx - x, -0.5f, -36.946f);
                                auto& original = probe_reference[step][sample];
                                if (place.x == 0 && place.y == 0) original = rgb;
                                JAGE_CHECK(rgb == original && rgb[0] > 0.9f && rgb[1] < 0.05f && rgb[2] < 0.05f);
                            }
                        }
                    }
                    second.camera = lens;
                    second.world = rn::Mat4::trs(eye, yaw, {1, 1, 1});
                    dev->begin_frame();
                    JAGE_CHECK(renderer.render_secondary_camera(world, second, target, state, td.width, td.height, settings));
                    dev->end_frame();
                    JAGE_CHECK(texture_bytes(*dev, target, td.width, td.height, 8, bytes));
                    if (image.size() != td.width * td.height * 4 || bytes.size() != image.size() * 2) { JAGE_CHECK(false); continue; }
                    if (place.x == 0 && place.y == 0) { reference = image; preview = bytes; }
                    if (reference.empty()) continue;
                    // Intersect pixel centres with the poster in the untranslated scene, leaving a pixel for sample coverage.
                    auto& pixels = interior[step];
                    if (pixels.empty()) for (std::uint32_t j = 0; j < td.height; ++j) for (std::uint32_t i = 0; i < td.width; ++i) {
                        const auto ray = rn::screen_point_to_ray(lens, local, td.width, td.height, {static_cast<float>(i) + 0.5f, static_cast<float>(j) + 0.5f});
                        const float t = (0.054f - ray.origin.z) / ray.direction.z;
                        if (std::fabs(ray.origin.x + t * ray.direction.x) > 1.35f || std::fabs(ray.origin.y + t * ray.direction.y - 1.5f) > 0.85f) continue;
                        pixels.push_back((j * td.width + i) * 4);
                    }
                    unsigned missed = 0;
                    for (const auto at : pixels) {
                        std::uint16_t rgb[3];
                        std::memcpy(rgb, bytes.data() + at * 2, sizeof rgb);
                        if (image[at] <= image[at + 1] + 100 || half_to_float(rgb[0]) < 0.9f || half_to_float(rgb[1]) > 0.05f ||
                            std::memcmp(&image[at], &reference[at], 3) != 0 || std::memcmp(&bytes[at * 2], &preview[at * 2], sizeof rgb) != 0) ++missed;
                    }
                    if (missed != 0) std::printf("    %.0f %.0f near %.3f step %zu samples %u prepass %d: %u of %zu poster pixels lost\n", double(place.x), double(place.y), double(near_distance), step, settings.msaa, int(settings.depth_normals_prepass), missed, pixels.size());
                    JAGE_CHECK(pixels.size() > 1500 && missed == 0);
                }
            }
        }
    }
    dev->destroy(target);
}

JAGE_TEST(runtime, pixel_camera_resolves_sub_viewports_and_odd_reference_sizes) {
    jage::scene::Camera2D grid;
    rn::Camera lens;
    auto world = rn::Mat4::translation(0.026f, -0.05f, 5);
    lens.viewport = {0.5f, 0, 0.5f, 1};
    JAGE_CHECK(rn::fit_camera_2d(grid, 2600, 800, lens, world));
    const rn::PixelRect right{1310, 40, 1280, 720};
    JAGE_CHECK(rn::camera_pixel_rect(lens, 2600, 800) == right);
    JAGE_CHECK(world.m[12] == 0 && world.m[13] == -0.0625f && lens.orthographic);
    const auto point = rn::world_to_screen_point(lens, world, 2600, 800, {0, -0.0625f, 0});
    JAGE_CHECK(point.x == 1950 && point.y == 400 && point.z == 5);
    const auto back = rn::screen_to_world_point(lens, world, 2600, 800, point);
    JAGE_CHECK(back.x == 0 && back.y == -0.0625f && back.z == 0);
    lens = {};
    JAGE_CHECK(!rn::fit_camera_2d(grid, 0, 0, lens, world));
    JAGE_CHECK(rn::fit_camera_2d(grid, 320, 240, lens, world));
    const rn::PixelRect small{0, 30, 320, 180};
    JAGE_CHECK(rn::camera_pixel_rect(lens, 320, 240) == small);
    grid.reference_width = 321;
    const auto half = rn::sprite_position_2d(grid, {}, {}, {0.01f, 0.01f});
    JAGE_CHECK(half.x == 0.03125f && half.y == 0);
    grid.pixel_snap = false;
    const jage::scene::Parallax2D layer{{0, 0.25f}, {1, 2}};
    const auto shifted = rn::sprite_position_2d(grid, layer, {5, 6}, {-3, 1});
    JAGE_CHECK(shifted.x == 1 && shifted.y == 4);
}

// Re-recording an existing library or graph material with identical content keeps its revision unchanged.
JAGE_TEST(runtime, rerecording_an_unchanged_material_keeps_its_revision) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("runtime-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime renderer")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::MaterialStore& ms = renderer.materials();
    rn::TextureStore& ts = renderer.textures();

    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {0.8f, 0.7f, 0.6f, 1.0f};
    lit.surface.smoothness = 0.28f;
    lit.surface.stencil_compare = rn::StencilCompare::Always;
    lit.surface.stencil_ref = 7;
    lit.surface.stencil_pass = rn::StencilOp::Replace;
    std::vector<std::string> issues;
    const std::uint32_t idx = rn::add_material_asset(ms, ts, "runtime/unchanged-lit", lit, {}, issues);
    JAGE_CHECK(idx != 0xFFFFFFFFu && issues.empty());
    const std::uint64_t rev0 = ms.revision(idx);

    const std::uint32_t idx2 = rn::add_material_asset(ms, ts, "runtime/unchanged-lit", lit, {}, issues);
    JAGE_CHECK(idx2 == idx && issues.empty() && ms.revision(idx) == rev0);
    ms.set_queue(idx, 2000u);
    ms.set_stencil(idx, rn::pack_stencil_state(lit.stencil()), lit.stencil().ref);
    JAGE_CHECK(ms.revision(idx) == rev0);

    // Shading-only edits advance revision while keeping shadow_hash stable; alpha-clip edits advance both.
    const std::uint64_t sh0 = ms.shadow_hash(idx);
    lit.surface.smoothness = 0.55f;
    const std::uint32_t idx3 = rn::add_material_asset(ms, ts, "runtime/unchanged-lit", lit, {}, issues);
    JAGE_CHECK(idx3 == idx && ms.revision(idx) > rev0 && ms.shadow_hash(idx) == sh0);
    lit.surface.alpha_clip = true;
    lit.surface.cutoff = 0.35f;
    JAGE_CHECK(rn::add_material_asset(ms, ts, "runtime/unchanged-lit", lit, {}, issues) == idx && ms.shadow_hash(idx) != sh0);
    const std::uint64_t sh_clip = ms.shadow_hash(idx);
    lit.surface.cutoff = 0.65f;
    JAGE_CHECK(rn::add_material_asset(ms, ts, "runtime/unchanged-lit", lit, {}, issues) == idx && ms.shadow_hash(idx) != sh_clip);
    const std::uint64_t rev_edit = ms.revision(idx);
    JAGE_CHECK(ms.remove("runtime/unchanged-lit"));
    const std::uint32_t reused = rn::add_material_asset(ms, ts, "runtime/reused-lit", lit, {}, issues);
    JAGE_CHECK(reused != idx && rn::MaterialStore::gpu_index(reused) == rn::MaterialStore::gpu_index(idx) && ms.revision(reused) > rev_edit);
    // an unchanged re-record of the slot's new owner answers its handle, not the bare slot
    JAGE_CHECK(rn::add_material_asset(ms, ts, "runtime/reused-lit", lit, {}, issues) == reused);

    // Shader graph materials with identical block and options keep their revision too.
    namespace sg = jage::shadergraph;
    jage::test::TempDir dir("unchanged-graph");
    sg::Graph graph = sg::new_graph("Unchanged", sg::TargetMaterial::Lit);
    std::string prop;
    JAGE_CHECK(sg::add_property(graph, "float", "Gloss", "_Gloss", prop, error));
    JAGE_CHECK(sg::save_graph(dir.child("unchanged.shadergraph"), graph, error));
    jage::core::json::Value mat = sg::default_material(graph, "unchanged.shadergraph", "unchanged");
    const std::uint32_t g0 = rn::load_graph_material(ms, ts, "runtime/unchanged-graph", mat, dir.path(), {}, issues);
    JAGE_CHECK(g0 != 0xFFFFFFFFu && issues.empty());
    const std::uint64_t grev0 = ms.revision(g0);
    JAGE_CHECK(rn::load_graph_material(ms, ts, "runtime/unchanged-graph", mat, dir.path(), {}, issues) == g0 && issues.empty() && ms.revision(g0) == grev0);
    mat.set("render_queue", jage::core::json::Value(2450));
    JAGE_CHECK(rn::load_graph_material(ms, ts, "runtime/unchanged-graph", mat, dir.path(), {}, issues) == g0 && ms.revision(g0) > grev0);
}

namespace {
// The passes the graph of the frame's further camera `place` kept, 1 the first in render order.
std::vector<std::string> further_camera_passes(const rn::Renderer& renderer, std::uint32_t place) {
    std::vector<std::string> names;
    const auto graphs = renderer.camera_graphs();
    for (std::size_t g = 0; g < graphs.size(); ++g) {
        if (renderer.camera_graph_place(g) != place) continue;
        for (const jage::rendergraph::PassStats& pass : graphs[g]->frame_data().passes) if (!pass.culled) names.push_back(pass.name);
    }
    return names;
}
bool any_pass(const std::vector<std::string>& names, std::string_view part) {
    return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return n.find(part) != std::string::npos; });
}
// The camera target scene with a sun that casts, and the settings of a frame whose every pass by size or content is on.
struct FurtherCameraRig {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("further-camera", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::CameraTargetScene scene;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    bool ok = false;
    bool start() {
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        ok = renderer->init(error) && rn::build_camera_target_scene(*renderer, world, scene, error);
        if (!ok) { std::printf("    %s\n", error.c_str()); return false; }
        world.get<rn::Light>(scene.sun)->shadows = true;
        const jage::ecs::Entity lamp = spawn(world, {0.5f, 1.5f, 1.0f}, {}, jage::ecs::type_id<rn::Light>());
        rn::Light* l = world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point;
        l->range = 6;
        l->shadows = true;
        settings.depth_normals_prepass = true;
        settings.contact_shadows = rn::ContactShadowsTier::High;
        settings.shadow_atlas = 4096;
        settings.shadow_level_resolution = 1024;
        world.advance_tick();
        return true;
    }
    bool frame() {
        std::vector<std::uint8_t> pixels;
        const bool drew = renderer->render_to_image(world, settings, pixels, error);
        if (!drew) std::printf("    %s\n", error.c_str());
        return drew;
    }
};
}  // namespace

JAGE_TEST(runtime, the_passes_of_a_further_camera_stand_under_its_place_in_render_order) {
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    // the second one draws first by its lower priority, without the cube and so without the prepass's draws, and clears by the sky
    const std::uint64_t texture = rig.renderer->create_render_texture("further/second", 48, 32);
    const jage::ecs::Entity second = spawn(rig.world, {0, 0.8f, 2.6f}, {}, jage::ecs::type_id<rn::Camera>());
    rn::Camera* c = rig.world.get<rn::Camera>(second);
    c->target_texture.id = texture;
    c->priority = -1;
    c->post_processing = false;
    rig.world.get<rn::Camera>(rig.scene.target_camera)->post_processing = true;
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame());
    const auto places = [&] {
        std::vector<std::uint32_t> out;
        for (std::size_t g = 0; g < rig.renderer->camera_graphs().size(); ++g) if (const std::uint32_t p = rig.renderer->camera_graph_place(g); p != 0) out.push_back(p);
        return out;
    };
    JAGE_CHECK(places() == (std::vector<std::uint32_t>{1, 2}));
    const std::vector<std::string> first = further_camera_passes(*rig.renderer, 1), after = further_camera_passes(*rig.renderer, 2);
    std::printf("    place 1: %zu passes, place 2: %zu passes\n", first.size(), after.size());
    JAGE_CHECK(any_pass(first, "forward") && any_pass(after, "forward") && !any_pass(first, "uber") && any_pass(after, "uber"));
    JAGE_CHECK(further_camera_passes(*rig.renderer, 3).empty());
    // a camera that is gone leaves no row behind
    rig.world.destroy(second);
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame());
    JAGE_CHECK(places() == std::vector<std::uint32_t>{1});
}

JAGE_TEST(runtime, a_further_camera_without_anything_to_draw_records_no_shadows_prepass_or_light_lists) {
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    constexpr std::string_view kOfSurfaces[] = {"shadow", "depth-normals", "cluster-"};
    rn::Camera* target = rig.world.get<rn::Camera>(rig.scene.target_camera);
    target->post_processing = false;
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame() && rig.frame());
    const std::vector<std::string> with = further_camera_passes(*rig.renderer, 1);
    JAGE_CHECK(any_pass(with, "shadows") && any_pass(with, "depth-normals"));
    rig.world.get<rn::Camera>(rig.scene.target_camera)->layers = 0;
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame() && rig.frame());
    const std::vector<std::string> without = further_camera_passes(*rig.renderer, 1);
    std::printf("    with the cube:");
    for (const std::string& n : with) std::printf(" %s", n.c_str());
    std::printf("\n    with no layer:");
    for (const std::string& n : without) std::printf(" %s", n.c_str());
    std::printf("\n");
    JAGE_CHECK(!without.empty());
    for (const std::string_view part : kOfSurfaces) JAGE_CHECK(!any_pass(without, part));
    // it still clears its texture
    jage::assets::Image img;
    JAGE_CHECK(rig.renderer->read_render_texture(rig.scene.render_texture, img) && img.width == 64 && img.height == 64);
    const float* rgba = reinterpret_cast<const float*>(img.pixels.data());
    bool even = !img.pixels.empty();
    for (std::size_t i = 4; even && i < static_cast<std::size_t>(img.width) * img.height * 4; ++i) even = rgba[i] == rgba[i % 4];
    JAGE_CHECK(even && rgba[2] > rgba[1] && rgba[1] > rgba[0]);
}

JAGE_TEST(runtime, a_layer_a_further_camera_takes_up_has_its_shadows_in_that_frame) {
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    rig.settings.contact_shadows = rn::ContactShadowsTier::Off;
    // a floor under the cube, on the layer the cube has
    const jage::ecs::Entity ground = spawn(rig.world, {0, -0.6f, 0}, {}, jage::ecs::type_id<rn::MeshRenderer>());
    rig.world.get<jage::scene::Transform>(ground)->scale = {6, 0.1f, 6};
    *rig.world.get<rn::MeshRenderer>(ground) = *rig.world.get_read<rn::MeshRenderer>(rig.scene.cube);
    // the camera's picture after `frames` frames with these layers, with its shadows or without them
    const auto picture = [&](std::uint32_t layers, bool shadows, int frames) {
        rn::Camera* c = rig.world.get<rn::Camera>(rig.scene.target_camera);
        c->layers = layers;
        c->effects.shadows = shadows;
        rig.world.advance_tick();
        for (int f = 0; f < frames; ++f) JAGE_CHECK(rig.frame());
        jage::assets::Image img;
        JAGE_CHECK(rig.renderer->read_render_texture(rig.scene.render_texture, img) && img.width == 64 && img.height == 64);
        std::vector<float> out(img.pixels.size() / sizeof(float));
        std::memcpy(out.data(), img.pixels.data(), out.size() * sizeof(float));
        return out;
    };
    const auto apart = [](const std::vector<float>& a, const std::vector<float>& b, float eps) {
        std::size_t n = a.size() == b.size() ? 0 : SIZE_MAX;
        for (std::size_t i = 0; n != SIZE_MAX && i + 3 < a.size(); i += 4) n += !near(a[i], b[i], eps) || !near(a[i + 1], b[i + 1], eps) || !near(a[i + 2], b[i + 2], eps) ? 1u : 0u;
        return n;
    };
    const std::vector<float> bright = picture(2, false, 2), shaded = picture(2, true, 2), empty = picture(0, true, 2), back = picture(2, true, 1);
    const std::size_t shadow = apart(bright, shaded, 0.02f), late = apart(shaded, back, 0.002f);
    std::printf("    the shadows change %zu of 4096 pixels, the first frame with the layer differs in %zu\n", shadow, late);
    JAGE_CHECK(shadow > 40 && late == 0 && apart(empty, shaded, 0.02f) > 40);
    JAGE_CHECK(any_pass(further_camera_passes(*rig.renderer, 1), "shadows"));
}

JAGE_TEST(runtime, a_feature_draws_over_a_further_camera_without_anything_to_draw) {
    // over every camera's picture, as an interface does
    struct Stamp final : rn::RendererFeature {
        rn::SceneLightNeed need = rn::SceneLightNeed::None;
        std::string_view name() const noexcept override { return "stamp"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingTransparents; }
        bool requires_motion_depth() const noexcept override { return false; }
        rn::SceneLightNeed takes_scene_light() const noexcept override { return need; }
        void record(rn::FeatureFrame& f) override {
            jage::rendergraph::PassDesc p;
            p.name = "stamp";
            jage::rendergraph::PassAttachment a;
            a.texture = f.color;
            a.clear[0] = 0.75f; a.clear[1] = 0.5f; a.clear[2] = 0.25f;
            p.colors = {a};
            p.execute = [](jage::rendergraph::PassContext&) {};
            (void)f.graph.add_pass(std::move(p));
        }
    };
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    auto feature = std::make_unique<Stamp>();
    Stamp& stamp = *feature;
    rig.renderer->add_feature(std::move(feature));
    rn::Camera* target = rig.world.get<rn::Camera>(rig.scene.target_camera);
    target->layers = 0;
    target->post_processing = false;
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame() && rig.frame());
    const std::vector<std::string> alone = further_camera_passes(*rig.renderer, 1);
    jage::assets::Image img;
    JAGE_CHECK(rig.renderer->read_render_texture(rig.scene.render_texture, img) && img.width == 64 && img.height == 64);
    const float* rgba = reinterpret_cast<const float*>(img.pixels.data());
    JAGE_CHECK(!img.pixels.empty() && rgba[0] > rgba[1] && rgba[1] > rgba[2] && rgba[2] > 0);
    JAGE_CHECK(any_pass(alone, "stamp") && !any_pass(alone, "cluster-") && !any_pass(alone, "shadow"));
    // one that shades with the scene's lights has their lists, and with their shadows those of the camera's casters: the cube casts and is not in the picture
    stamp.need = rn::SceneLightNeed::Lists;
    JAGE_CHECK(rig.frame());
    const std::vector<std::string> lists = further_camera_passes(*rig.renderer, 1);
    rig.world.get<rn::MeshRenderer>(rig.scene.cube)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    rig.world.get<rn::Camera>(rig.scene.target_camera)->layers = 2;
    rig.world.advance_tick();
    JAGE_CHECK(rig.frame());
    const std::vector<std::string> unseen = further_camera_passes(*rig.renderer, 1);
    stamp.need = rn::SceneLightNeed::Shadows;
    JAGE_CHECK(rig.frame());
    const std::vector<std::string> shaded = further_camera_passes(*rig.renderer, 1);
    JAGE_CHECK(any_pass(lists, "cluster-") && !any_pass(lists, "shadow"));
    JAGE_CHECK(any_pass(unseen, "cluster-") && !any_pass(unseen, "shadow") && any_pass(shaded, "cluster-") && any_pass(shaded, "shadows"));
    for (const std::vector<std::string>* passes : {&alone, &lists, &unseen, &shaded}) JAGE_CHECK(!any_pass(*passes, "depth-normals") && !any_pass(*passes, "contact"));
}

JAGE_TEST(runtime, a_camera_saved_before_it_could_choose_draws_every_effect) {
    rn::link_renderer_components();
    const jage::schema::Type* type = jage::schema::find_type("Camera");
    JAGE_CHECK(type != nullptr);
    if (type == nullptr) return;
    const auto read = [&](std::string_view text, rn::Camera& camera) {
        jage::core::json::Value v;
        jage::core::json::ParseError parse_error;
        std::vector<jage::schema::Issue> issues;
        return jage::core::json::parse(text, v, parse_error) && jage::schema::from_json(*type, v, &camera, issues) && issues.empty();
    };
    rn::Camera old, chosen, back;
    JAGE_CHECK(read(R"({"$v": 2, "fov": 45})", old) && old.fov == 45 && old.effects == rn::CameraEffects{});
    rn::CameraEffects cheap;
    cheap.clouds = cheap.shadows = false;
    JAGE_CHECK(read(R"({"$v": 2, "effects": {"clouds": false, "shadows": false}})", chosen) && chosen.effects == cheap);
    JAGE_CHECK(read(jage::core::json::write(jage::schema::to_json(*type, &chosen)), back) && back.effects == cheap);
}

// The scene's file as an engine before the choice wrote it: a save writes the objects that changed and no default into this one.
JAGE_TEST(runtime, a_save_keeps_a_camera_without_a_choice_byte_for_byte) {
    namespace scene = jage::scene;
    rn::link_renderer_components();
    const jage::schema::Type* type = jage::schema::find_type("Camera");
    JAGE_CHECK(type != nullptr);
    if (type == nullptr) return;
    const jage::test::TempDir dir("camera-without-a-choice");
    std::vector<scene::Issue> issues;
    scene::LocalId view, other;
    {
        scene::Document written;
        view = written.create("View", {}).id;
        other = written.create("Other", {}).id;
        const rn::Camera camera{};
        jage::core::json::Value held = jage::schema::to_json(*type, &camera);
        JAGE_CHECK(held.erase("effects"));
        written.find(view)->components["Camera"] = held;
        JAGE_CHECK(written.save(dir.path(), issues));
    }
    const std::string name = "objects/" + view.str() + ".json";
    std::string before, after;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(dir.path(), name), before) && before.find("\"fov\"") != std::string::npos && before.find("effects") == std::string::npos);
    scene::Document doc;
    JAGE_CHECK(doc.load(dir.path(), issues) && issues.empty());
    const scene::OlderForms older = doc.older_forms();
    std::vector<scene::FileChange> changes;
    JAGE_CHECK(doc.changed_files(dir.path(), doc.files(), older, changes, issues) && changes.empty());
    doc.find(other)->name = "Edited";
    JAGE_CHECK(doc.changed_files(dir.path(), doc.files(), older, changes, issues) && changes.size() == 1 && changes[0].name == "objects/" + other.str() + ".json");
    for (const scene::FileChange& c : changes) JAGE_CHECK(jage::platform::write_text(jage::platform::join(dir.path(), c.name), c.text));
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(dir.path(), name), after) && after == before);
    // edited itself, it names every effect, all of them on
    JAGE_CHECK(scene::apply(doc, scene::cmd_set_property(view, "Camera", "fov", jage::core::json::Value(45.0))).ok);
    const jage::core::json::Value* effects = doc.find(view)->components.at("Camera").find("effects");
    const rn::CameraEffects all{};
    JAGE_CHECK(effects != nullptr && jage::core::json::write(*effects) == jage::core::json::write(jage::schema::to_json(*jage::schema::find_type("CameraEffects"), &all)));
}

JAGE_TEST(runtime, an_effect_a_camera_leaves_out_takes_its_passes_and_the_frame_camera_keeps_what_it_holds) {
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    auto feature = std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{});
    const rn::AmbientOcclusionFeature& occlusion = *feature;
    rig.renderer->add_feature(std::move(feature));
    const auto passes = [&](const rn::CameraEffects& effects) {
        rig.world.get<rn::Camera>(rig.scene.target_camera)->effects = effects;
        rig.world.advance_tick();
        for (int f = 0; f < 3; ++f) JAGE_CHECK(rig.frame());
        return further_camera_passes(*rig.renderer, 1);
    };
    struct Row { const char* name; bool rn::CameraEffects::*effect; std::string_view pass; };
    constexpr Row kRows[] = {{"shadows", &rn::CameraEffects::shadows, "shadows"}, {"ambient_occlusion", &rn::CameraEffects::ambient_occlusion, "ao-"},
                             {"contact_shadows", &rn::CameraEffects::contact_shadows, "contact-shadows"}};
    // by the start of the name: the contact shadows have the shadows in theirs
    const auto has = [](const std::vector<std::string>& names, std::string_view start) { return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return n.starts_with(start); }); };
    const std::vector<std::string> all = passes({});
    for (const Row& row : kRows) JAGE_CHECK(has(all, row.pass));
    for (const Row& row : kRows) {
        rn::CameraEffects effects;
        effects.*row.effect = false;
        const std::vector<std::string> left = passes(effects);
        const rn::RenderStats& frame = rig.renderer->stats();
        std::printf("    without %s: %zu of %zu passes, the frame camera draws %u sun levels and keeps %u\n", row.name, left.size(), all.size(), frame.sun_shadow_views_rendered, frame.sun_shadow_views_cached);
        JAGE_CHECK(!has(left, row.pass));
        // the contact shadows continue the shadow maps, so they go with them
        for (const Row& other : kRows) if (&other != &row) JAGE_CHECK(has(left, other.pass) == !(row.effect == &rn::CameraEffects::shadows && other.effect == &rn::CameraEffects::contact_shadows));
        JAGE_CHECK(frame.sun_shadow_views_rendered == 0 && frame.sun_shadow_views_cached > 0);
        JAGE_CHECK(occlusion.form() != rn::AmbientOcclusionForm::Off && occlusion.history_used());
    }
}

JAGE_TEST(runtime, a_camera_without_fog_draws_the_picture_of_a_scene_without_fog) {
    FurtherCameraRig rig;
    if (!jage::test::require_graphics_device(rig.dev, "further cameras")) return;
    JAGE_CHECK(rig.start());
    if (!rig.ok) return;
    const jage::ecs::Entity environment = spawn(rig.world, {}, {}, jage::ecs::type_id<rn::Environment>());
    const auto picture = [&](bool scene_fog, bool camera_fog) {
        rn::Environment* env = rig.world.get<rn::Environment>(environment);
        env->fog = scene_fog;
        env->fog_mode = rn::FogMode::Exponential;
        env->fog_density = 0.4f;
        env->fog_color = {0.8f, 0.2f, 0.7f, 1};
        rig.world.get<rn::Camera>(rig.scene.target_camera)->effects.fog = camera_fog;
        rig.world.advance_tick();
        jage::assets::Image img;
        JAGE_CHECK(rig.frame() && rig.frame() && rig.renderer->read_render_texture(rig.scene.render_texture, img));
        return img.pixels;
    };
    const auto bare = picture(false, true), fogged = picture(true, true), chosen = picture(true, false);
    JAGE_CHECK(!bare.empty() && fogged != bare && chosen == bare);
}

namespace {
// A device that plays another backend, with validation or without, and keeps the markers of its lists, each with the one around it.
class MarkedDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    MarkedDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "marked"), caps_(std::move(caps)) {}
    void play(jage::rhi::Backend backend, bool validating) { caps_.backend = backend; validating_ = validating; markers.clear(); }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    bool validation() const noexcept override { return validating_; }
    jage::rhi::CommandList* create_command_list(jage::rhi::QueueType q, std::string_view n) override {
        jage::rhi::CommandList* l = ForwardingDevice::create_command_list(q, n);
        return l != nullptr ? new List(*l, *this) : nullptr;
    }
    void destroy_command_list(jage::rhi::CommandList* l) override {
        if (l == nullptr) return;
        auto* own = static_cast<List*>(l);
        ForwardingDevice::destroy_command_list(&own->inner());
        delete own;
    }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> lists) override {
        std::vector<jage::rhi::CommandList*> inner;
        for (jage::rhi::CommandList* l : lists) inner.push_back(&static_cast<List*>(l)->inner());
        return ForwardingDevice::submit(q, inner);
    }
    std::vector<std::pair<std::string, std::string>> markers;  // the marker around, the marker

private:
    struct List final : jage::rhi::testing::ForwardingList {
        List(jage::rhi::CommandList& inner, MarkedDevice& device) : ForwardingList(inner), device_(device) {}
        void begin() override { open_.clear(); ForwardingList::begin(); }
        void push_marker(std::string_view n) override {
            {
                std::lock_guard lock(device_.mutex_);  // the graph records on several threads
                device_.markers.emplace_back(open_.empty() ? std::string() : open_.back(), n);
            }
            open_.emplace_back(n);
            ForwardingList::push_marker(n);
        }
        void pop_marker() override { JAGE_CHECK(!open_.empty()); if (!open_.empty()) open_.pop_back(); ForwardingList::pop_marker(); }
        MarkedDevice& device_;
        std::vector<std::string> open_;
    };
    jage::rhi::Capabilities caps_;
    bool validating_ = false;
    std::mutex mutex_;
};
}  // namespace

// The crash report of Direct3D 12 names a draw by the markers around it: material, shader, mesh and level in the prepass, the forward pass and the shadow views.
JAGE_TEST(runtime, each_draw_of_a_pass_is_named_under_direct3d_with_validation_alone) {
    auto native = jage::test::try_create_native_device("jage-draw-names");
    if (!jage::test::require_graphics_device(native, "draw names")) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    MarkedDevice dev(std::move(native), caps);
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    jage::ecs::World world;
    rn::CameraTargetScene scene;
    if (!rn::build_camera_target_scene(renderer, world, scene, error)) { JAGE_CHECK(false); return; }
    world.get<rn::MeshRenderer>(scene.cube)->layers = 1;
    world.get<rn::Light>(scene.sun)->shadows = true;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.depth_normals_prepass = true;
    settings.sun_shadow_cache = false;  // every frame draws its casters
    const auto passes = [&](jage::rhi::Backend backend, bool validating) {
        dev.play(backend, validating);
        world.advance_tick();
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        std::set<std::string> out;
        for (const auto& [pass, marker] : dev.markers)
            if (marker.starts_with("material ") && marker.find(", shader Lit, mesh runtime/cube level 0, queue 2000") != std::string::npos && out.insert(pass).second) std::printf("    %s: %s\n", pass.c_str(), marker.c_str());
        const bool named = std::any_of(dev.markers.begin(), dev.markers.end(), [](const auto& m) { return m.second.starts_with("material "); });
        JAGE_CHECK(!dev.markers.empty() && named == (validating && backend == jage::rhi::Backend::D3D12));
        return out;
    };
    (void)passes(caps.backend, false);  // the programs are made here, before the device plays another one
    const std::set<std::string> named = passes(jage::rhi::Backend::D3D12, true);
    for (const char* pass : {"depth-normals", "shadows"}) JAGE_CHECK(named.contains(pass));
    JAGE_CHECK(std::any_of(named.begin(), named.end(), [](const std::string& pass) { return pass.starts_with("forward"); }));
    (void)passes(caps.backend == jage::rhi::Backend::D3D12 ? jage::rhi::Backend::Vulkan : caps.backend, true);
    (void)passes(jage::rhi::Backend::D3D12, false);
}
