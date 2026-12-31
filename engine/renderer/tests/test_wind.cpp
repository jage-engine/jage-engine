// Wind sway of the Lit family on the GPU (manual chapter 15, "Wind sway"): silhouette, shadow, motion, still materials, cost.
#include <algorithm>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "velocity_reader.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;

namespace {
constexpr std::uint32_t kWidth = 160, kHeight = 90;

// A unit box standing on its pivot: y from 0 to 1, so its base never sways and its top sways whole at _WindHeight 1.
jage::assets::MeshPrimitive standing_box() {
    jage::assets::MeshPrimitive p = rn::make_cube(1.0f);
    for (auto& v : p.positions) v.y += 0.5f;
    return p;
}

struct WindScene {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    ecs::World world;
    std::vector<ecs::Entity> trees;
    std::uint32_t swaying = 0, still = 0;
    bool open(const char* name) {
        dev = jage::test::try_create_native_device(name, true);
        if (!jage::test::require_graphics_device(dev != nullptr, "the wind sway")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    renderer: %s\n", error.c_str()); JAGE_CHECK(false); return false; }
        renderer->bind_mesh(6390, renderer->meshes().add_primitive("test/wind-box", standing_box()));
        renderer->bind_mesh(6391, renderer->meshes().add_primitive("test/wind-ground", rn::make_plane(40.0f, 1)));
        rn::MaterialAsset tree;
        tree.shader = "Flat";
        tree.surface.base_color = {0.80f, 0.12f, 0.08f, 1.0f};
        tree.surface.smoothness = 0.1f;
        tree.surface.wind_sway = 2.0f;
        tree.surface.wind_frequency = 0.5f;
        tree.surface.wind_height = 1.0f;
        swaying = renderer->materials().add("0000000000006392", tree.record(), "Flat", false, false);
        tree.surface.wind_sway = 0.0f;
        still = renderer->materials().add("0000000000006393", tree.record(), "Flat", false, false);
        rn::MaterialAsset ground;
        ground.shader = "Lit";
        ground.surface.base_color = {0.2f, 0.2f, 0.2f, 1.0f};
        ground.surface.smoothness = 0.1f;
        renderer->bind_material(6392, swaying);
        renderer->bind_material(6393, still);
        renderer->bind_material(6394, renderer->materials().add("0000000000006394", ground.record(), "Lit", false, false));
        const ecs::TypeId cam_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        const ecs::Entity cam = world.create(cam_t);
        world.get<jage::scene::Transform>(cam)->position = {0, 2.0f, 7.0f};
        world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-12, 0, 0);
        world.get<rn::Camera>(cam)->clear_color = {0.55f, 0.70f, 0.95f, 1.0f};
        const ecs::TypeId light_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        const ecs::Entity light = world.create(light_t);
        world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-30, 30, 0);
        rn::Light* sun = world.get<rn::Light>(light);
        sun->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sun, 1.5f);
        sun->shadows = true;
        const ecs::TypeId mesh_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const ecs::Entity floor = world.create(mesh_t);
        world.get<rn::MeshRenderer>(floor)->mesh.id = 6391;
        world.get<rn::MeshRenderer>(floor)->material.id = 6394;
        return true;
    }
    ecs::Entity add_tree(const jage::schema::Vec3& at, std::uint64_t material) {
        const ecs::TypeId mesh_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const ecs::Entity e = world.create(mesh_t);
        world.get<jage::scene::Transform>(e)->position = at;
        world.get<jage::scene::Transform>(e)->scale = {0.8f, 3.0f, 0.8f};
        world.get<rn::MeshRenderer>(e)->mesh.id = 6390;
        world.get<rn::MeshRenderer>(e)->material.id = material;
        trees.push_back(e);
        return e;
    }
    void wind(float x, float z) {
        rn::FrameOverride& o = renderer->frame_override();
        o.wind = true;
        o.wind_velocity[0] = x; o.wind_velocity[1] = 0; o.wind_velocity[2] = z;
    }
};

rn::RenderSettings wind_settings(double seconds) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = kWidth;
    s.height = kHeight;
    s.shadows = true;
    s.environment_amortised = false;
    s.time_seconds = seconds;
    return s;
}

// The tree's red pixels in its top rows (the crown) and the pixels its shadow darkens against the frame without it.
struct Shapes { double crown_x = 0, shadow_x = 0; std::uint32_t crown = 0, shadow = 0; };
bool reddish(const std::uint8_t* p) { return p[0] > p[1] + 20 && p[0] > p[2] + 20; }
Shapes shapes(const std::vector<std::uint8_t>& px, const std::vector<std::uint8_t>& empty) {
    Shapes s;
    std::uint32_t top = kHeight;
    for (std::uint32_t y = 0; y < kHeight && top == kHeight; ++y)
        for (std::uint32_t x = 0; x < kWidth; ++x) if (reddish(&px[(static_cast<std::size_t>(y) * kWidth + x) * 4])) { top = y; break; }
    for (std::uint32_t y = 0; y < kHeight; ++y)
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kWidth + x) * 4;
            if (reddish(&px[i])) {
                if (y < top + 6) { s.crown_x += x; ++s.crown; }
            } else if (static_cast<int>(px[i + 1]) + 12 < static_cast<int>(empty[i + 1])) {
                s.shadow_x += x;
                ++s.shadow;
            }
        }
    if (s.crown > 0) s.crown_x /= s.crown;
    if (s.shadow > 0) s.shadow_x /= s.shadow;
    return s;
}
}  // namespace

JAGE_TEST(urpshadersgpu, wind_sway_moves_a_flat_trees_silhouette_and_its_shadow_between_two_times) {
    const jage::test::QuietDevices quiet;
    WindScene ws;
    if (!ws.open("wind-sway-silhouette")) return;
    const ecs::Entity tree = ws.add_tree({0, 0, 0}, 6392);
    ws.wind(20.0f, 0.0f);
    std::string error;
    std::vector<std::uint8_t> empty, at0, at1, again;
    ws.world.get<jage::scene::Transform>(tree)->position = {0, -50, 0};
    for (std::uint32_t f = 0; f <= ws.renderer->still_frames(); ++f) JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.0), empty, error));
    ws.world.advance_tick();
    ws.world.get<jage::scene::Transform>(tree)->position = {0, 0, 0};
    for (std::uint32_t f = 0; f <= ws.renderer->still_frames(); ++f) JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.5), at0, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(1.5), at1, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(1.5), again, error));
    const Shapes a = shapes(at0, empty), b = shapes(at1, empty);
    std::printf("    crown %u pixels at x %.2f, then %u at x %.2f; shadow %u pixels at x %.2f, then %u at x %.2f\n", a.crown, a.crown_x, b.crown, b.crown_x, a.shadow, a.shadow_x, b.shadow,
                b.shadow_x);
    JAGE_CHECK(a.crown > 5 && b.crown > 5 && a.shadow > 30 && b.shadow > 30);
    // the wave is 0.27 at 0.5 s and -0.50 at 1.5 s: the top leans 1 m less along +x, and its shadow with it
    JAGE_CHECK(a.crown_x - b.crown_x > 2.0);
    JAGE_CHECK(a.shadow_x - b.shadow_x > 0.5);
    JAGE_CHECK(at1 == again);
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/wind-sway.rgba";
    std::vector<std::uint8_t> ref;
    const bool metal = ws.dev->capabilities().backend == jage::rhi::Backend::Metal;
    if (jage::test::load_reference(ref_file, at1, ref, metal)) {
        const std::size_t diff = jage::rhi::compare_reference(at1, ref, metal ? 1 : 4);
        const std::size_t max_diff = metal ? 0u : at1.size() / 200u;
        if (diff > max_diff) { std::printf("    %s: %zu bytes beyond the bound (at most %zu)\n", ref_file.c_str(), diff, max_diff); jage::test::keep_actual(ref_file, at1); }
        JAGE_CHECK(diff <= max_diff);
    }
}

JAGE_TEST(urpshadersgpu, wind_sway_writes_motion_on_the_crown_and_none_at_the_trunk_base) {
    const jage::test::QuietDevices quiet;
    WindScene ws;
    if (!ws.open("wind-sway-motion")) return;
    (void)ws.add_tree({0, 0, 0}, 6392);
    ws.wind(20.0f, 0.0f);
    auto reader = std::make_unique<rn::test::VelocityReader>(*ws.dev);
    rn::test::VelocityReader* velocity = reader.get();
    ws.renderer->add_feature(std::move(reader));
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.40), img, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.45), img, error));
    JAGE_CHECK(velocity->saw_velocity && velocity->width() == kWidth);
    const std::vector<float> v = velocity->pixels();
    JAGE_CHECK(v.size() == static_cast<std::size_t>(kWidth) * kHeight * 2);
    if (v.size() != static_cast<std::size_t>(kWidth) * kHeight * 2) return;
    // the tree's rows: its top rows are the crown, its lowest rows the trunk's base on the ground
    std::uint32_t top = kHeight, bottom = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y)
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* p = &img[(static_cast<std::size_t>(y) * kWidth + x) * 4];
            if (p[0] > p[1] + 20) { top = std::min(top, y); bottom = std::max(bottom, y); }
        }
    JAGE_CHECK(top + 10 < bottom);
    if (top + 10 >= bottom) return;
    float crown = 0, base = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y)
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* p = &img[(static_cast<std::size_t>(y) * kWidth + x) * 4];
            if (p[0] <= p[1] + 20) continue;
            const std::size_t i = (static_cast<std::size_t>(y) * kWidth + x) * 2;
            const float m = std::hypot(v[i], v[i + 1]);
            if (y <= top + 2) crown = std::max(crown, m);
            if (y + 1 >= bottom) base = std::max(base, m);
        }
    std::printf("    rows %u to %u: the crown moves %.3f pixels a frame, the trunk's base %.4f\n", top, bottom, static_cast<double>(crown), static_cast<double>(base));
    JAGE_CHECK(crown > 0.1f);
    JAGE_CHECK(base < crown * 0.05f);
}

JAGE_TEST(urpshadersgpu, a_material_without_wind_sway_renders_the_same_bytes_in_any_wind) {
    const jage::test::QuietDevices quiet;
    JAGE_CHECK(rn::GpuMaterial{}.wind[0] == 0.0f && !rn::GpuMaterial{}.sways() && rn::wind_sway_reach(rn::GpuMaterial{}) == 0.0f);
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    JAGE_CHECK(!lit.record().sways());
    WindScene ws;
    if (!ws.open("wind-sway-still")) return;
    (void)ws.add_tree({0, 0, 0}, 6393);
    std::string error;
    std::vector<std::uint8_t> calm, gale;
    for (std::uint32_t f = 0; f < ws.renderer->still_frames(); ++f) JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.5), calm, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.5), calm, error));
    ws.wind(30.0f, -12.0f);
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.5), gale, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, wind_settings(0.5), gale, error));
    JAGE_CHECK(!calm.empty() && calm == gale);
}

// A thousand swaying props: transforms rewritten on the CPU each frame (the still material) against the sway on the GPU.
JAGE_TEST(urpshadersgpu, a_thousand_swaying_props_write_no_instance_record_a_frame) {
    const jage::test::QuietDevices quiet;
    WindScene ws;
    if (!ws.open("wind-sway-cost")) return;
    for (int i = 0; i < 1000; ++i) (void)ws.add_tree({static_cast<float>(i % 40) * 1.2f - 24.0f, 0, -static_cast<float>(i / 40) * 1.2f}, 6393);
    ws.wind(8.0f, 0.0f);
    std::string error;
    std::vector<std::uint8_t> img;
    constexpr int kFrames = 60;
    rn::RenderSettings s = wind_settings(0.0);
    s.width = 64;
    s.height = 36;
    // wall and process CPU time a frame (every thread), and the instance records written
    auto run = [&](bool cpu, std::uint32_t& written, double& wall_ms, double& cpu_ms) {
        for (int f = 0; f < 3; ++f) JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, img, error));
        written = 0;
        const auto start = std::chrono::steady_clock::now();
        const std::clock_t clock_start = std::clock();
        for (int f = 0; f < kFrames; ++f) {
            s.time_seconds = static_cast<double>(f + 1) / 60.0;
            if (cpu) {
                // what the game did before: each tree leans by its sway, its transform rewritten
                ws.world.advance_tick();
                for (const ecs::Entity e : ws.trees) {
                    jage::scene::Transform* t = ws.world.get<jage::scene::Transform>(e);
                    const double phase = 2.0 * 3.141592653589793 * 0.5 * s.time_seconds + static_cast<double>(t->position.x) * 0.071;
                    t->rotation = rn::quat_from_euler_degrees(0, 0, static_cast<float>(4.0 * std::sin(phase)));
                }
            }
            JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, img, error));
            written += ws.renderer->stats().store_written;
        }
        wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / kFrames;
        cpu_ms = 1000.0 * static_cast<double>(std::clock() - clock_start) / CLOCKS_PER_SEC / kFrames;
    };
    std::uint32_t cpu_written = 0, gpu_written = 0;
    double cpu_wall = 0, cpu_ms = 0, gpu_wall = 0, gpu_ms = 0;
    run(true, cpu_written, cpu_wall, cpu_ms);
    ws.world.advance_tick();
    for (const ecs::Entity e : ws.trees) {
        ws.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(0, 0, 0);
        ws.world.get<rn::MeshRenderer>(e)->material.id = 6392;
    }
    ws.world.advance_tick();
    run(false, gpu_written, gpu_wall, gpu_ms);
    std::printf("    1000 props, %d frames at 64x36: transforms on the CPU %.2f ms a frame (%.2f ms of CPU time) and %u records written; sway on the GPU %.2f ms (%.2f ms of CPU time) and %u written\n",
                kFrames, cpu_wall, cpu_ms, cpu_written, gpu_wall, gpu_ms, gpu_written);
    JAGE_CHECK(cpu_written >= 1000u * kFrames);
    JAGE_CHECK(gpu_written == 0);
}

// The shader's gust field and the engine's are one field: 4096 places round an origin far out, sharp readers and swinging ones, now and a frame before
JAGE_TEST(urpshadersgpu, the_shaders_gust_fronts_are_the_engines) {
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    namespace w = jage::weather;
    auto dev = jage::test::try_create_native_device("gust fronts", true);
    if (!jage::test::require_graphics_device(dev != nullptr, "the gust fronts")) return;
    if (!dev->capabilities().compute) return;
    const jage::test::TempDir dir("gust-fronts", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()));
    const std::string source = jage::platform::join(dir.path(), "gust_check.slang"), lib = sh::engine_library_path();
    JAGE_CHECK(jage::platform::write_text(source,
        "import gusts;\nStructuredBuffer<GustRows> gRows;\nStructuredBuffer<float4> gPlaces;\nRWStructuredBuffer<float4> gAnswers;\n"
        "[shader(\"compute\")] [numthreads(64, 1, 1)] void csMain(uint3 id : SV_DispatchThreadID) {\n    float4 at = gPlaces[id.x];\n"
        "    gAnswers[id.x] = float4(gust_shares(gust_fronts(gRows[0], at.xy, at.z, at.w), 1.0), 0.0, 0.0);\n}\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path(), jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
    req.entry = "csMain";
    req.stage = sh::Stage::Compute;
    req.target = r::shader_target(*dev);
    const sh::CompileResult built = sh::compile(req);
    if (!built.ok) std::printf("    %s\n", built.diagnostics.c_str());
    JAGE_CHECK(built.ok);
    if (!built.ok) return;
    std::vector<r::ShaderBinding> bindings;
    std::uint32_t slot[3] = {};
    for (const sh::Binding& b : built.bindings) {
        bindings.push_back(r::ShaderBinding{b.name, r::BindingKind::StorageBuffer, b.set, b.slot, b.size, b.writable, b.texture});
        for (std::uint32_t i = 0; i < 3; ++i) if (b.name == std::string_view(i == 0 ? "gRows" : i == 1 ? "gPlaces" : "gAnswers")) slot[i] = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = built.code;
    sd.entry = sh::entry_function_name("csMain");
    sd.bindings = bindings;
    sd.threadgroup[0] = 64; sd.threadgroup[1] = sd.threadgroup[2] = 1;
    sd.code_hash = built.key;
    sd.name = "gust-check";
    const std::unique_ptr<r::ShaderObject> shader = dev->create_shader(sd);
    JAGE_CHECK(shader != nullptr);
    if (!shader) return;
    r::ComputePipelineDesc cd;
    cd.compute = shader.get();
    cd.name = "gust-check";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cd);
    constexpr std::uint32_t kPlaces = 4096;
    constexpr double kOrigin[2] = {31'744.0, -18'432.0}, kSeconds = 7'213.4, kFrame = 1.0 / 60.0;
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.wind_speed = 11; we.wind_direction = 64; we.gustiness = 0.8f;
    const w::ResolvedWeather resolved = w::resolve(we, 0, 60);
    const w::GustField now = w::gust_field(resolved, kSeconds), before = w::gust_field(resolved, kSeconds - kFrame);
    const w::GustRows rows = w::gust_rows(now, before, kOrigin[0], kOrigin[1]);
    std::vector<float> places(std::size_t{kPlaces} * 4);
    for (std::uint32_t i = 0; i < kPlaces; ++i) {
        float* at = &places[std::size_t{i} * 4];
        at[0] = static_cast<float>(i % 64) * 3.7f - 118.0f; at[1] = static_cast<float>(i / 64) * 4.1f - 131.0f;
        at[2] = i % 3 == 0 ? 0.0f : 0.4f * static_cast<float>(i % 7); at[3] = 0.1f + 0.1f * static_cast<float>(i % 8);
    }
    const auto buffer = [&](std::uint64_t size, r::MemoryKind memory, std::uint32_t usage, const void* data) {
        r::BufferDesc d;
        d.size = size; d.memory = memory; d.usage = usage; d.name = "gust-check";
        const r::BufferHandle b = dev->create_buffer(d);
        JAGE_CHECK(b.valid());
        if (data != nullptr) { std::memcpy(dev->map(b), data, size); dev->unmap(b); }
        return b;
    };
    const std::uint64_t bytes = places.size() * sizeof(float);
    const r::BufferHandle in_rows = buffer(sizeof rows, r::MemoryKind::Upload, r::BufferUsage::Storage, &rows), in_places = buffer(bytes, r::MemoryKind::Upload, r::BufferUsage::Storage, places.data());
    const r::BufferHandle out = buffer(bytes, r::MemoryKind::Device, r::BufferUsage::Storage | r::BufferUsage::CopySource, nullptr), back = buffer(bytes, r::MemoryKind::Readback, r::BufferUsage::CopyDest, nullptr);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "gust-check");
    cl->begin();
    const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier({}, to_write);
    r::ComputePassDesc pass;
    pass.name = "gust-check";
    cl->begin_compute_pass(pass);
    cl->set_pipeline(pipe);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[0], in_rows, 0);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[1], in_places, 0);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[2], out, 0);
    cl->dispatch(kPlaces / 64, 1, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_back[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_back);
    cl->copy_buffer(out, 0, back, 0, bytes);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    std::vector<float> answers(places.size());
    std::memcpy(answers.data(), dev->map(back), bytes);
    dev->unmap(back);
    double off[2] = {}, least = 9, most = -9;
    for (std::uint32_t i = 0; i < kPlaces; ++i) {
        const float* at = &places[std::size_t{i} * 4];
        const double x = kOrigin[0] + static_cast<double>(at[0]), z = kOrigin[1] + static_cast<double>(at[1]);
        const w::GustReader reader{at[2], at[3]};
        const double here = static_cast<double>(w::gust_answer(now, x, z, reader)), then = static_cast<double>(w::gust_answer(before, x, z, reader));
        off[0] = std::max(off[0], std::fabs(here - static_cast<double>(answers[std::size_t{i} * 4])));
        off[1] = std::max(off[1], std::fabs(then - static_cast<double>(answers[std::size_t{i} * 4 + 1])));
        least = std::min(least, here); most = std::max(most, here);
    }
    std::printf("    %u places, shares %.3f to %.3f: the shader is %.5f off now, %.5f off a frame before\n", kPlaces, least, most, off[0], off[1]);
    JAGE_CHECK(most - least > 0.5 && off[0] < 0.004 && off[1] < 0.004);
    for (const r::BufferHandle b : {in_rows, in_places, out, back}) dev->destroy(b);
    dev->destroy_command_list(cl);
    dev->destroy(pipe);
}

// Wind sway phase and cast shadow stay invariant across a Flat SceneOrigin shift (manual 18).
JAGE_TEST(urpshadersgpu, wind_sway_stays_invariant_across_a_flat_origin_shift) {
    WindScene ws;
    if (!ws.open("wind-flat-origin-shift")) return;
    const ecs::Entity origin_e = ws.world.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin* origin = ws.world.get<jage::scene::SceneOrigin>(origin_e);
    origin->space = jage::scene::WorldSpace::Flat;
    origin->ecef = {0.0, 0.0, 0.0};
    (void)ws.add_tree({-1.5f, 0.0f, 0.0f}, 6392);
    (void)ws.add_tree({1.5f, 0.0f, -0.5f}, 6392);
    ws.wind(14.0f, 3.0f);
    const rn::RenderSettings s = wind_settings(1.25);
    std::vector<std::uint8_t> before, after;
    std::string error;
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, before, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, before, error));
    const double sx = 517.0, sy = 15.0, sz = -313.0;
    origin->ecef = {sx, sy, sz};
    ecs::Query roots(ws.world, ecs::QueryDesc{{ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : roots.chunks()) {
        for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) {
            t.position.x -= static_cast<float>(sx);
            t.position.y -= static_cast<float>(sy);
            t.position.z -= static_cast<float>(sz);
        }
    }
    ws.world.advance_tick();
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, after, error));
    JAGE_CHECK(ws.renderer->render_to_image(ws.world, s, after, error));
    double sum = 0.0;
    int worst = 0;
    for (std::size_t i = 0; i < before.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const int d = std::abs(static_cast<int>(before[i + static_cast<std::size_t>(c)]) - static_cast<int>(after[i + static_cast<std::size_t>(c)]));
            sum += static_cast<double>(d);
            worst = std::max(worst, d);
        }
    }
    const double mean = sum / static_cast<double>(before.size() / 4 * 3);
    std::printf("    sway flat shift (517, 15, -313): mean=%.4f/255 worst=%d/255\n", mean, worst);
    JAGE_CHECK(mean < 0.5 && worst <= 12);
}
