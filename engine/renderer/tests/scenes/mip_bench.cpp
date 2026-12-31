// source: own, manual 15 "Mip bias"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace {
struct MipReplay {
    core::BenchSession& session;
    Renderer& renderer;
    ecs::World& world;
    ecs::Entity camera;
    bool paced;
    std::int64_t epoch = 0, render_end_ns = 0;
    std::array<std::uint32_t, 60> changes{};
    std::uint32_t rolling = 0;
    std::int64_t start_ns = 0, uploads = 0, over = 0, over_with_copy = 0;
    static void move(void* data, std::uint64_t step) {
        auto& self = *static_cast<MipReplay*>(data);
        self.start_ns = platform::monotonic_ns();
        constexpr float path[] = {10, 20, 32, 41, 52, 61, 72};
        const auto warmup = self.session.setup().warmup;
        const auto frame = step < warmup ? 0u : static_cast<std::uint32_t>(std::min<std::uint64_t>(step - warmup, 3599));
        const auto segment = frame / 600;
        const float fraction = static_cast<float>(frame % 600) / 600.0f;
        const float x = path[segment] + fraction * (path[segment + 1] - path[segment]);
        self.world.advance_tick();
        self.world.get<scene::Transform>(self.camera)->position = {x, 0, 7};
    }
    static void report(void* data, std::uint64_t step) {
        auto& self = *static_cast<MipReplay*>(data);
        if (self.epoch == 0) self.epoch = self.start_ns;
        const auto pace = [&] {
            if (!self.paced) return;
            const auto deadline = self.epoch + static_cast<std::int64_t>(step + 1) * 1'000'000'000 / 60;
            const auto left = deadline - platform::monotonic_ns();
            if (left > 0) platform::sleep_ns(left);
        };
        if (step < self.session.setup().warmup) { pace(); return; }
        const auto elapsed = self.render_end_ns - self.start_ns;
        const auto stats = self.renderer.textures().streaming_stats();
        const bool copy = self.renderer.mip_upload_ns() > 0 || self.renderer.mip_copy_job_ns() > 0;
        if (copy) ++self.uploads;
        if (elapsed > 1'000'000'000 / 60) {
            ++self.over;
            if (copy) ++self.over_with_copy;
        }
        self.session.counter("mip_copy_frames", self.uploads);
        self.session.counter("mip_frame_over_budget", self.over);
        self.session.counter("mip_copy_frame_over_budget", self.over_with_copy);
        self.session.counter("mip_copy_frame_ns", copy ? elapsed : 0);
        auto& oldest = self.changes[step % self.changes.size()];
        self.rolling -= oldest;
        oldest = stats.visible_changes;
        self.rolling += oldest;
        self.session.counter("mip_chains", stats.chains);
        self.session.counter("mip_full_bytes", static_cast<std::int64_t>(stats.full_bytes));
        self.session.counter("mip_resident_bytes", static_cast<std::int64_t>(stats.resident_bytes));
        self.session.counter("mip_reserved_bytes", static_cast<std::int64_t>(stats.reserved_bytes));
        self.session.counter("mip_upload_ns", self.renderer.mip_upload_ns() + stats.preparation_ns);
        self.session.counter("mip_copy_job_ns", self.renderer.mip_copy_job_ns());
        self.session.counter("mip_prepare_ns", stats.preparation_ns);
        self.session.counter("mip_create_job_ns", stats.creation_job_ns);
        self.session.counter("mip_pending", stats.pending);
        self.session.counter("mip_rebound", stats.rebound);
        self.session.counter("mip_visible_changes_60_frames", self.rolling);
        pace();
    }
};

core::BenchOutcome run_mip_bench(core::BenchSession& session, const void*, std::string& error) {
    std::int64_t budget = 0, paced = 0;
    if (!session.integer("paced", 0, 1, paced, error)) return core::BenchOutcome::BadInput;
    if (!session.integer("budget_mib", 1, 16384, budget, error)) return core::BenchOutcome::BadInput;
    std::int64_t reference = 0;
    if (!session.integer("resident_control", 0, 1, reference, error)) return core::BenchOutcome::BadInput;
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    auto dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    const auto camera = world.create<scene::Transform, Camera, TextureStreaming>();
    auto& policy = *world.get<TextureStreaming>(camera);
    policy.budget_mib = reference ? 0u : static_cast<std::uint32_t>(budget);
    policy.texels_per_pixel = 2.0f;
    renderer.bind_mesh(1, renderer.meshes().add_primitive("mip/box", make_cube(0.98f)));
    std::vector<assets::Image> mips;
    for (std::uint32_t side = 512; side > 0; side /= 2) {
        auto& image = mips.emplace_back();
        image.width = image.height = side;
        image.pixels.resize(static_cast<std::size_t>(side) * side * 4, 255);
    }
    for (std::uint32_t i = 0; i < 1537; ++i) {
        if (i && i % 64 == 0) {
            renderer.textures().wait_mip_writes();
            renderer.textures().tick();
        }
        const auto key = "mip/box/" + std::to_string(i);
        for (auto& level : mips) {
            for (std::size_t p = 0; p < level.pixels.size(); p += 4) {
                const auto n = static_cast<std::uint32_t>(p / 4);
                const auto check = (n % level.width) ^ (n / level.width);
                level.pixels[p] = static_cast<std::uint8_t>(i * 13 + (check & 32u));
                level.pixels[p + 1] = static_cast<std::uint8_t>(i * 31 + (check & 64u));
            }
        }
        GpuMaterial material{};
        // The two colour channels repeat every 256 boxes. The control keeps those exact textures at full resolution.
        if (reference) {
            const auto source = "mip/box/" + std::to_string(i % 256);
            material.base_map = i < 256 ? renderer.textures().add_mips(source, mips) : renderer.textures().find(source);
        } else {
            material.base_map = renderer.textures().add_streamed_mips(key, mips);
        }
        if (!material.base_map) { error = "unable to bind " + key; return core::BenchOutcome::Failed; }
        renderer.bind_material(i + 2, renderer.materials().add(key, material, "Unlit", false, false));
        const auto box = world.create<scene::Transform, MeshRenderer>();
        world.get<scene::Transform>(box)->position = {static_cast<float>(i / 10), static_cast<float>(i % 10) - 4.5f, 0};
        world.get<MeshRenderer>(box)->mesh.id = 1;
        world.get<MeshRenderer>(box)->material.id = i + 2;
    }
    renderer.textures().wait_mip_writes();
    RenderSettings settings = test_scene_settings();
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    settings.shadows = false;
    MipReplay replay{session, renderer, world, camera, paced == 1};
    MipReplay::move(&replay, 0);
    return run_bench_frames(session, *dev, renderer, world, settings, {MipReplay::move, MipReplay::report, &replay, &replay.render_end_ns}, error);
}

constexpr core::BenchParameter kMipParams[] = {
    {"budget_mib", "512", "resident texture mip budget in MiB"},
    {"resident_control", "0", "use all 256 distinct textures at full detail without camera streaming for a frame timing comparison"},
    {"paced", "1", "pace at 60 Hz between measured frames, 0 to run without a frame cap"},
};
}  // namespace
}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/mip-streaming",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "60 second camera replay across a gallery of 2 GiB of streamed textures",
    .steps = 3600,
    .warmup = 720,
    .width = 1280,
    .height = 720,
    .parameters = jage::renderer::kMipParams,
    .run = &jage::renderer::run_mip_bench,
});
